/* Linux: cc -O2 -Idriver/include tools/vulkan_blit_layers.c -ldl -o blit_layers
 * blit_layers driver.so [iterations]
 * Verify one mixed-region BGRA8 -> RGBA8 command per filter. Optional timing
 * measures a single 1280x720 blit per submit, including the queue wait. */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

#define T(s) .sType = VK_STRUCTURE_TYPE_##s
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r_); return 1; } } while (0)
#define LOAD(fn) PFN_##fn fn = (PFN_##fn)get(instance, #fn); \
   if (!fn) { fprintf(stderr, "%s missing\n", #fn); return 1; }
#define SRC VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL
#define DST VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL
#define LAYERS(base, count) {VK_IMAGE_ASPECT_COLOR_BIT, 0, base, count}
enum { W = 1280, H = 720, N = 5, BYTES = W * H * N * 4 };
static const VkImageSubresourceRange all = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, N};

static uint8_t
channel(int layer, int x, int y, int c)
{
   /* Different alpha per layer, with exact 2x2 averages for linear filtering. */
   if (c == 3) return 24 + 48 * layer;
   return 4 * (1 + (x * (c + 1) + y * (5 - c) + 11 * layer + 7 * c) % 63);
}

static int
verify(const uint8_t *data, int linear)
{
   unsigned bad = 0;
   for (int z = 0; z < N; z++)
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++, data += 4)
            for (int c = 0; c < 4; c++) {
               int ref = 0; /* Layer 0 and the unblitted border must stay clear. */
               if (z == 1)
                  ref = channel(3, x, y, c);
               else if (z == 2 || z == 3)
                  ref = channel(z - 1, W - 1 - x, y, c);
               else if (z == 4 && !linear)
                  ref = channel(4, x / 2, H / 2 - 1 - y / 2, c);
               else if (z == 4 && x >= 7 && x < W / 2 + 7 && y >= 9 && y < H / 2 + 9) {
                  int sx = 2 * (x - 7), sy = H - 2 * (y - 9) - 2;
                  for (int i = 0; i < 4; i++)
                     ref += channel(4, sx + i % 2, sy + i / 2, c) / 4;
               }
               /* One UNORM step for linear filtering, exact clear and nearest. */
               if (abs(ref - data[c]) > (linear && ref != 0 ? 1 : 0)) {
                  if (!bad)
                     fprintf(stderr, "layer=%d x=%d y=%d c=%d got=%d expected=%d\n",
                             z, x, y, c, data[c], ref);
                  bad++;
                  break;
               }
            }
   printf("filter=%s pixels=%d bad_pixels=%u\n", linear ? "linear" : "nearest", W*H*N, bad);
   return bad != 0;
}

static uint64_t
raw_ns(void)
{
   struct timespec t;
   clock_gettime(CLOCK_MONOTONIC_RAW, &t);
   return t.tv_sec * UINT64_C(1000000000) + t.tv_nsec;
}

static void
transition(PFN_vkCmdPipelineBarrier barrier, VkCommandBuffer cmd, VkImage image,
           VkImageLayout old, VkImageLayout next)
{
   VkImageMemoryBarrier b = {T(IMAGE_MEMORY_BARRIER),
      .srcAccessMask = old == DST ? VK_ACCESS_TRANSFER_WRITE_BIT : 0,
      .dstAccessMask = next == DST ? VK_ACCESS_TRANSFER_WRITE_BIT : VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = old, .newLayout = next, .image = image, .subresourceRange = all,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED};
   barrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
           0, 0, NULL, 0, NULL, 1, &b);
}

int
main(int argc, char **argv)
{
   char *end = NULL;
   long loops = argc == 3 ? strtol(argv[2], &end, 10) : 0;
   if (argc < 2 || argc > 3 || (end && (end == argv[2] || *end || loops < 0 || loops > 100000))) {
      fprintf(stderr, "usage: %s driver.so [iterations]\n", argv[0]);
      return 2;
   }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get) get = dlsym(lib, "vkGetInstanceProcAddr");
   if (!get) return 1;
   VkInstance instance = VK_NULL_HANDLE;
   LOAD(vkCreateInstance);
   VkApplicationInfo app = {T(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {T(INSTANCE_CREATE_INFO), .pApplicationInfo = &app};
   CHECK(vkCreateInstance(&ici, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices); LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
   LOAD(vkGetPhysicalDeviceMemoryProperties); LOAD(vkCreateDevice); LOAD(vkGetDeviceQueue);
   LOAD(vkCreateImage); LOAD(vkCreateBuffer); LOAD(vkAllocateMemory); LOAD(vkMapMemory);
   LOAD(vkGetImageMemoryRequirements); LOAD(vkGetBufferMemoryRequirements);
   LOAD(vkBindImageMemory); LOAD(vkBindBufferMemory); LOAD(vkCreateCommandPool);
   LOAD(vkAllocateCommandBuffers); LOAD(vkBeginCommandBuffer); LOAD(vkEndCommandBuffer);
   LOAD(vkCmdPipelineBarrier); LOAD(vkCmdBlitImage); LOAD(vkCmdClearColorImage);
   LOAD(vkCmdCopyBufferToImage); LOAD(vkCmdCopyImageToBuffer); LOAD(vkQueueSubmit);
   LOAD(vkQueueWaitIdle); LOAD(vkDestroyCommandPool); LOAD(vkUnmapMemory);
   LOAD(vkDestroyBuffer); LOAD(vkDestroyImage); LOAD(vkFreeMemory);
   LOAD(vkDestroyDevice); LOAD(vkDestroyInstance);

   VkPhysicalDevice gpu;
   uint32_t n = 1, family = 0;
   VkResult result = vkEnumeratePhysicalDevices(instance, &n, &gpu);
   if (!n || (result != VK_SUCCESS && result != VK_INCOMPLETE)) return 1;
   VkQueueFamilyProperties families[32];
   n = 32;
   vkGetPhysicalDeviceQueueFamilyProperties(gpu, &n, families);
   while (family < n && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
   if (family == n) return 1;
   float priority = 0.5f;
   VkDeviceQueueCreateInfo qci = {T(DEVICE_QUEUE_CREATE_INFO), .queueFamilyIndex = family,
      .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo dci = {T(DEVICE_CREATE_INFO), .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VkDevice dev;
   CHECK(vkCreateDevice(gpu, &dci, NULL, &dev));
   VkQueue q;
   vkGetDeviceQueue(dev, family, 0, &q);

   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(gpu, &mp);
   VkImage img[2];
   VkBuffer buf;
   VkDeviceMemory mem[3];
   for (int i = 0; i < 3; i++) {
      VkMemoryRequirements req;
      VkMemoryPropertyFlags flags = 0;
      if (i < 2) {
         VkImageCreateInfo ci = {T(IMAGE_CREATE_INFO), .imageType = VK_IMAGE_TYPE_2D,
            .format = i ? VK_FORMAT_R8G8B8A8_UNORM : VK_FORMAT_B8G8R8A8_UNORM,
            .extent = {W,H,1}, .mipLevels = 1, .arrayLayers = N, .samples = VK_SAMPLE_COUNT_1_BIT,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT};
         CHECK(vkCreateImage(dev, &ci, NULL, &img[i]));
         vkGetImageMemoryRequirements(dev, img[i], &req);
      } else {
         VkBufferCreateInfo ci = {T(BUFFER_CREATE_INFO), .size = BYTES,
            .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
         CHECK(vkCreateBuffer(dev, &ci, NULL, &buf));
         vkGetBufferMemoryRequirements(dev, buf, &req);
         flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
      }
      uint32_t t = 0;
      while (t < mp.memoryTypeCount && (!(req.memoryTypeBits & (1u << t)) ||
             (mp.memoryTypes[t].propertyFlags & flags) != flags)) t++;
      if (t == mp.memoryTypeCount) return 1;
      VkMemoryAllocateInfo ai = {T(MEMORY_ALLOCATE_INFO), .allocationSize = req.size, .memoryTypeIndex = t};
      CHECK(vkAllocateMemory(dev, &ai, NULL, &mem[i]));
      if (i < 2) CHECK(vkBindImageMemory(dev, img[i], mem[i], 0));
      else CHECK(vkBindBufferMemory(dev, buf, mem[i], 0));
   }
   void *map;
   CHECK(vkMapMemory(dev, mem[2], 0, BYTES, 0, &map));
   uint8_t *p = map;
   for (int z = 0; z < N; z++)
      for (int y = 0; y < H; y++)
         for (int x = 0; x < W; x++, p += 4)
            for (int c = 0; c < 4; c++)
               p[c == 0 || c == 2 ? 2 - c : c] = channel(z, x, y, c);

   VkCommandPool pool;
   VkCommandPoolCreateInfo pci = {T(COMMAND_POOL_CREATE_INFO), .queueFamilyIndex = family,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   CHECK(vkCreateCommandPool(dev, &pci, NULL, &pool));
   VkCommandBuffer cmd;
   VkCommandBufferAllocateInfo cai = {T(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   CHECK(vkAllocateCommandBuffers(dev, &cai, &cmd));
   VkCommandBufferBeginInfo begin = {T(COMMAND_BUFFER_BEGIN_INFO)};
   VkSubmitInfo submit = {T(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &cmd};
   VkBufferImageCopy copy = {.imageSubresource = LAYERS(0,N), .imageExtent = {W,H,1}};
   CHECK(vkBeginCommandBuffer(cmd, &begin));
   transition(vkCmdPipelineBarrier, cmd, img[0], VK_IMAGE_LAYOUT_UNDEFINED, DST);
   vkCmdCopyBufferToImage(cmd, buf, img[0], DST, 1, &copy);
   transition(vkCmdPipelineBarrier, cmd, img[0], DST, SRC);
   transition(vkCmdPipelineBarrier, cmd, img[1], VK_IMAGE_LAYOUT_UNDEFINED, DST);
   CHECK(vkEndCommandBuffer(cmd));
   CHECK(vkQueueSubmit(q, 1, &submit, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(q));

   for (int linear = 0; linear <= 1; linear++) {
      VkFilter filter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
      VkImageBlit regions[] = {
         {LAYERS(3,1), {{0,0,0},{W,H,1}}, LAYERS(1,1), {{0,0,0},{W,H,1}}},
         {LAYERS(1,2), {{W,0,0},{0,H,1}}, LAYERS(2,2), {{0,0,0},{W,H,1}}},
         {LAYERS(4,1), {{0,H/2,0},{W/2,0,1}}, LAYERS(4,1), {{0,0,0},{W,H,1}}},
      };
      if (linear)
         regions[2] = (VkImageBlit){LAYERS(4,1), {{0,H,0},{W,0,1}},
                                   LAYERS(4,1), {{7,9,0},{W/2+7,H/2+9,1}}};
      CHECK(vkBeginCommandBuffer(cmd, &begin));
      vkCmdClearColorImage(cmd, img[1], DST, &(VkClearColorValue){0}, 1, &all);
      transition(vkCmdPipelineBarrier, cmd, img[1], DST, DST);
      vkCmdBlitImage(cmd, img[0], SRC, img[1], DST, 3, regions, filter);
      transition(vkCmdPipelineBarrier, cmd, img[1], DST, SRC);
      vkCmdCopyImageToBuffer(cmd, img[1], SRC, buf, 1, &copy);
      transition(vkCmdPipelineBarrier, cmd, img[1], SRC, DST);
      VkMemoryBarrier host = {T(MEMORY_BARRIER), .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                              .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &host, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      CHECK(vkQueueSubmit(q, 1, &submit, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(q));
      if (verify(map, linear)) return 1;
      if (!loops) continue;
      CHECK(vkBeginCommandBuffer(cmd, &begin));
      transition(vkCmdPipelineBarrier, cmd, img[1], DST, DST);
      vkCmdBlitImage(cmd, img[0], SRC, img[1], DST, 1, regions, filter);
      CHECK(vkEndCommandBuffer(cmd));
      for (int i = 0; i < 8; i++) {
         CHECK(vkQueueSubmit(q, 1, &submit, VK_NULL_HANDLE));
         CHECK(vkQueueWaitIdle(q));
      }
      uint64_t start = raw_ns();
      for (long i = 0; i < loops; i++) {
         CHECK(vkQueueSubmit(q, 1, &submit, VK_NULL_HANDLE));
         CHECK(vkQueueWaitIdle(q));
      }
      uint64_t finish = raw_ns();
      printf("filter=%s iterations=%ld submit_wait_us=%.3f start_raw_ns=%" PRIu64
             " end_raw_ns=%" PRIu64 "\n", linear ? "linear" : "nearest", loops,
             (finish - start) / (1000.0 * loops), start, finish);
   }
   vkDestroyCommandPool(dev, pool, NULL);
   vkUnmapMemory(dev, mem[2]);
   vkDestroyBuffer(dev, buf, NULL);
   for (int i = 0; i < 2; i++) vkDestroyImage(dev, img[i], NULL);
   for (int i = 0; i < 3; i++) vkFreeMemory(dev, mem[i], NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(instance, NULL);
   dlclose(lib);
   return 0;
}
