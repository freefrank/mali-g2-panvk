/* Exercise PanVK display-buffer allocation and release on a running Wayland
 * server. The surface has no window role and stays off screen.
 * usage: vulkan_display_wsi DRIVER.so direct|fallback
 * direct expects one DroidDeck connection per RGBA image, fallback none.
 * WSI_BENCH_ONLY skips pixel readback. Timed iterations always exclude it. */
#define VK_USE_PLATFORM_WAYLAND_KHR
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <wayland-client.h>
#include <dirent.h>
#include <linux/dma-buf.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <time.h>
#include <sys/stat.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

static struct wl_compositor *compositor;

static void
global(void *data, struct wl_registry *registry, uint32_t id, const char *name, uint32_t version)
{
   if (!strcmp(name, "wl_compositor"))
      compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
}

static void removed(void *data, struct wl_registry *registry, uint32_t id) {}

static uint64_t
clock_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC, &t);
   return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

/* This stand-alone process owns just one swapchain. Look for each frame's
 * unique alpha value in the exported WSI buffers, including on the blit path. */
static int
check_frame(uint32_t word)
{
   DIR *fds = opendir("/proc/self/fd");
   if (!fds)
      return 1;
   const size_t pixels = 1280 * 720;
   const size_t bytes = pixels * 4;
   struct dirent *entry;
   int matched = 0;
   while (!matched && (entry = readdir(fds))) {
      if (entry->d_name[0] == '.')
         continue;
      int fd = atoi(entry->d_name);
      struct stat info;
      char target[64];
      ssize_t n = readlinkat(dirfd(fds), entry->d_name, target, sizeof(target));
      if (n < 8 || memcmp(target, "/dmabuf:", 8) || fstat(fd, &info) ||
          info.st_size < (off_t)bytes)
         continue;
      const uint32_t *p = mmap(NULL, bytes, PROT_READ, MAP_SHARED, fd, 0);
      if (p == MAP_FAILED)
         continue;
      struct dma_buf_sync sync = {.flags = DMA_BUF_SYNC_READ | DMA_BUF_SYNC_START};
      if (!ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync)) {
         uint32_t *copy = malloc(bytes);
         if (copy) {
            memcpy(copy, p, bytes);
            size_t j = 0;
            while (j < pixels && copy[j] == word)
               j++;
            matched = j == pixels;
            free(copy);
         }
         sync.flags = DMA_BUF_SYNC_READ | DMA_BUF_SYNC_END;
         if (ioctl(fd, DMA_BUF_IOCTL_SYNC, &sync))
            matched = 0;
      }
      munmap((void *)p, bytes);
   }
   closedir(fds);
   return !matched;
}

static int
display_connections(void)
{
   int count = 0;
   DIR *fds = opendir("/proc/self/fd");
   if (!fds)
      return -1;
   struct dirent *entry;
   while ((entry = readdir(fds))) {
      if (entry->d_name[0] == '.')
         continue;
      struct sockaddr_un addr = {0};
      socklen_t size = sizeof(addr);
      if (!getpeername(atoi(entry->d_name), (struct sockaddr *)&addr, &size) &&
          size < sizeof(addr) &&
          addr.sun_family == AF_UNIX &&
          strstr(addr.sun_path, "/droiddeck-display-buffers"))
         count++;
   }
   closedir(fds);
   return count;
}

int
main(int argc, char **argv)
{
   if (argc != 3 || (strcmp(argv[2], "direct") && strcmp(argv[2], "fallback")) || !getuid())
      return 2;
   const unsigned frames = 96;
   const int verify = !getenv("WSI_BENCH_ONLY");
   setbuf(stdout, NULL);
   struct wl_display *display = wl_display_connect(NULL);
   if (!display) {
      perror("wl_display_connect");
      return 1;
   }
   struct wl_registry *registry = wl_display_get_registry(display);
   const struct wl_registry_listener listener = {global, removed};
   wl_registry_add_listener(registry, &listener, NULL);
   if (wl_display_roundtrip(display) < 0 || !compositor)
      return 1;

   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get)
      return 1;
   VkInstance instance = NULL;
   LOAD(vkCreateInstance);
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "display_wsi", .apiVersion = VK_API_VERSION_1_1};
   const char *extensions[] = {"VK_KHR_surface", "VK_KHR_wayland_surface"};
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app,
      .enabledExtensionCount = 2, .ppEnabledExtensionNames = extensions}, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkCreateDevice);
   LOAD(vkCreateWaylandSurfaceKHR);
   LOAD(vkGetPhysicalDeviceSurfaceFormatsKHR);
   LOAD(vkGetPhysicalDeviceSurfaceCapabilitiesKHR);
   LOAD(vkCreateSwapchainKHR);
   LOAD(vkGetSwapchainImagesKHR);
   LOAD(vkDestroySwapchainKHR);
   LOAD(vkDestroySurfaceKHR);
   LOAD(vkDestroyDevice);
   LOAD(vkDestroyInstance);
   VkPhysicalDevice phys;
   uint32_t count = 1;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, &phys));
   if (!count) return 1;
   float priority = 1;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueCount = 1, .pQueuePriorities = &priority};
   const char *ext = "VK_KHR_swapchain";
   VkDevice dev;
   CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 1,
      .ppEnabledExtensionNames = &ext}, NULL, &dev));


   LOAD(vkGetDeviceQueue);
   LOAD(vkCreateCommandPool);
   LOAD(vkAllocateCommandBuffers);
   LOAD(vkCreateSemaphore);
   LOAD(vkAcquireNextImageKHR);
   LOAD(vkBeginCommandBuffer);
   LOAD(vkCmdPipelineBarrier);
   LOAD(vkCmdClearColorImage);
   LOAD(vkEndCommandBuffer);
   LOAD(vkQueueSubmit);
   LOAD(vkQueuePresentKHR);
   LOAD(vkQueueWaitIdle);
   LOAD(vkDestroySemaphore);
   LOAD(vkDestroyCommandPool);

   VkQueue queue;
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT}, NULL, &pool));
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1}, &cmd));
   VkSemaphore acquired, rendered;
   const VkSemaphoreCreateInfo si = {.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
   CHECK(vkCreateSemaphore(dev, &si, NULL, &acquired));
   CHECK(vkCreateSemaphore(dev, &si, NULL, &rendered));

   const struct {
      VkFormat format;
      VkImageUsageFlags usage;
   } cases[] = {
      {VK_FORMAT_B8G8R8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT},
      {VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT},
      {VK_FORMAT_R8G8B8A8_SRGB, VK_IMAGE_USAGE_TRANSFER_DST_BIT},
      {VK_FORMAT_B8G8R8A8_SRGB, VK_IMAGE_USAGE_TRANSFER_DST_BIT},
   };
   for (unsigned i = 0; i < sizeof(cases) / sizeof(*cases); i++) {
      struct wl_surface *wl = wl_compositor_create_surface(compositor);
      VkSurfaceKHR surface;
      CHECK(vkCreateWaylandSurfaceKHR(instance, &(VkWaylandSurfaceCreateInfoKHR){
         VK_STRUCTURE_TYPE_WAYLAND_SURFACE_CREATE_INFO_KHR, NULL, 0, display, wl}, NULL, &surface));
      VkSurfaceFormatKHR formats[64];
      count = 64;
      CHECK(vkGetPhysicalDeviceSurfaceFormatsKHR(phys, surface, &count, formats));
      uint32_t j = 0;
      while (j < count && (formats[j].format != cases[i].format ||
                           formats[j].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR))
         j++;
      if (j == count) {
         fprintf(stderr, "format %d not advertised\n", cases[i].format);
         return 1;
      }
      VkSurfaceCapabilitiesKHR caps;
      CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(phys, surface, &caps));
      if ((caps.supportedUsageFlags & cases[i].usage) != cases[i].usage ||
          !(caps.supportedCompositeAlpha & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR))
         return 1;
      VkSwapchainKHR chain;
      CHECK(vkCreateSwapchainKHR(dev, &(VkSwapchainCreateInfoKHR){
         .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = surface,
         .minImageCount = caps.minImageCount, .imageFormat = cases[i].format,
         .imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR, .imageExtent = {1280, 720},
         .imageArrayLayers = 1, .imageUsage = cases[i].usage,
         .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
         .presentMode = VK_PRESENT_MODE_MAILBOX_KHR, .clipped = VK_TRUE}, NULL, &chain));
      CHECK(vkGetSwapchainImagesKHR(dev, chain, &count, NULL));
      if (wl_display_roundtrip(display) < 0 || !count) return 1;
      int rgba = cases[i].format == VK_FORMAT_R8G8B8A8_UNORM ||
                 cases[i].format == VK_FORMAT_R8G8B8A8_SRGB;
      int active = display_connections();
      VkImage images[16];
      if (count > 16) return 1;
      CHECK(vkGetSwapchainImagesKHR(dev, chain, &count, images));
      const unsigned warmup = 12;
      uint64_t start = 0;
      for (unsigned f = 0; f < warmup + frames; f++) {
         if (f == warmup)
            start = clock_ns();
         uint32_t idx;
         CHECK(vkAcquireNextImageKHR(dev, chain, 2000000000, acquired, VK_NULL_HANDLE, &idx));
         CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
         VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            .image = images[idx], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &barrier);
         unsigned alpha = 128 + (f & 63);
         VkClearColorValue color = {{1, (float)(f & 1), 0, alpha / 255.0f}};
         vkCmdClearColorImage(cmd, images[idx], barrier.newLayout, &color, 1, &barrier.subresourceRange);
         barrier.oldLayout = barrier.newLayout;
         barrier.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
         barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
         barrier.dstAccessMask = 0;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                              0, 0, NULL, 0, NULL, 1, &barrier);
         CHECK(vkEndCommandBuffer(cmd));
         const VkPipelineStageFlags wait = VK_PIPELINE_STAGE_TRANSFER_BIT;
         CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){VK_STRUCTURE_TYPE_SUBMIT_INFO, NULL,
            1, &acquired, &wait, 1, &cmd, 1, &rendered}, VK_NULL_HANDLE));
         CHECK(vkQueuePresentKHR(queue, &(VkPresentInfoKHR){VK_STRUCTURE_TYPE_PRESENT_INFO_KHR,
            NULL, 1, &rendered, 1, &chain, &idx, NULL}));
         CHECK(vkQueueWaitIdle(queue));
         if (wl_display_roundtrip(display) < 0) return 1;
         if (verify && f < warmup) {
            uint32_t expected = (alpha << 24) | ((f & 1) << 8) * 255 |
               (rgba ? 0xff : 0xff0000);
            if (check_frame(expected)) {
               fprintf(stderr, "format %d frame %u expected %08x\n", cases[i].format, f, expected);
               return 1;
            }
         }
      }
      uint64_t elapsed = clock_ns() - start;
      printf("checked=%u us_per_frame=%.3f ", verify ? warmup : 0, elapsed / (frames * 1e3));
      vkDestroySwapchainKHR(dev, chain, NULL);
      vkDestroySurfaceKHR(instance, surface, NULL);
      wl_surface_destroy(wl);
      if (wl_display_roundtrip(display) < 0) return 1;
      int left = display_connections();
      printf("format=%d usage=%u images=%u registered=%d left=%d\n",
             cases[i].format, cases[i].usage, count, active, left);
      if (left || active != (rgba && !strcmp(argv[2], "direct") ? (int)count : 0))
         return 1;
   }
   vkDestroySemaphore(dev, acquired, NULL);
   vkDestroySemaphore(dev, rendered, NULL);
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(instance, NULL);
   wl_compositor_destroy(compositor);
   wl_registry_destroy(registry);
   wl_display_disconnect(display);
   return 0;
}
