/* cc -O2 -Idriver/include tools/vulkan_copy_bounds.c -ldl -o copy_bounds
 * copy_bounds driver.so    (Linux ICD or Android Vulkan HAL)
 * STORAGE rules out AFBC on PanVK, keeping writes on the compute path.
 * Exercise 64x1x1, 16x16x1 and both choices of alignment for mixed copies. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#ifdef __ANDROID__
#include <hardware/hwvulkan.h>
#endif
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define T(s) .sType = VK_STRUCTURE_TYPE_##s
#define CHECK(expr) do { VkResult r_ = (expr); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #expr, r_); exit(1); } } while (0)
#define F(name) ((PFN_##name)get(instance, #name))
#define LAYERS(z,n) {VK_IMAGE_ASPECT_COLOR_BIT, 0, z, n}
#define GENERAL VK_IMAGE_LAYOUT_GENERAL
enum { W = 157, H = 61, N = 6, PITCH = 181, ROWS = 73,
       SLOT = PITCH * ROWS * (N + 2) * 4, SIZE = 4 * SLOT };
static VkInstance instance;
static PFN_vkGetInstanceProcAddr get;
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
static uint8_t expected[SIZE];

static VkDeviceMemory
allocate(VkMemoryRequirements req, VkMemoryPropertyFlags flags)
{
   for (unsigned i = 0; i < mp.memoryTypeCount; i++) {
      if ((req.memoryTypeBits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags) {
         VkDeviceMemory mem;
         VkMemoryAllocateInfo ai = {T(MEMORY_ALLOCATE_INFO), .allocationSize = req.size, .memoryTypeIndex = i};
         CHECK(F(vkAllocateMemory)(dev, &ai, NULL, &mem));
         return mem;
      }
   }
   fprintf(stderr, "missing memory type\n");
   exit(1);
}

/* Each slot has leading/trailing padding, gaps between rows and between layers. */
static unsigned
offset(unsigned slot, unsigned z, unsigned x, unsigned y)
{
   return slot * SLOT + 4 * (((z + 1) * ROWS + y + 5) * PITCH + x + 9);
}

static void
reference(uint8_t *mapped)
{
   memset(expected, 0xcd, SIZE);
   for (unsigned i = 0; i < SLOT; i++)
      expected[i] = (i * 31u + (i >> 5) + (i >> 13) * 13u) & 255;
   memcpy(mapped, expected, SIZE);
   for (int z = 0; z < N; z++)
      for (int y = 0; y < H; y++) {
         memset(expected + offset(1,z,0,y), 0x49, W * 4);
         memset(expected + offset(2,z,0,y), 0xb6, W * 4);
      }
   for (int z = 0; z < 3; z++) {
      for (int y = 0; y < 37; y++)
         memcpy(expected + offset(1,z+1,5,y+7), expected + offset(0,z,0,y), 133*4);
      for (int y = 0; y < 25; y++)
         memcpy(expected + offset(2,z+2,3,y+4), expected + offset(1,z+1,14,y+13), 119*4);
      for (int y = 0; y < 23; y++)
         memcpy(expected + offset(3,z,0,y), expected + offset(2,z+2,7,y+5), 107*4);
   }
}

static void
barrier(VkCommandBuffer cmd, int host)
{
   VkMemoryBarrier b = {T(MEMORY_BARRIER), .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = host ? VK_ACCESS_HOST_READ_BIT :
                             VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
   F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
      host ? VK_PIPELINE_STAGE_HOST_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
}

static int
run(VkCommandBuffer cmd, VkQueue q, VkBuffer buf, uint8_t *mapped, unsigned mode)
{
   const VkImageTiling tiling[] = {mode & 1 ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR,
                                  mode & 2 ? VK_IMAGE_TILING_OPTIMAL : VK_IMAGE_TILING_LINEAR};
   VkImage img[2];
   VkDeviceMemory mem[2];
   reference(mapped);
   VkCommandBufferBeginInfo begin = {T(COMMAND_BUFFER_BEGIN_INFO)};
   CHECK(F(vkBeginCommandBuffer)(cmd, &begin));
   for (int i = 0; i < 2; i++) {
      VkImageCreateInfo ci = {T(IMAGE_CREATE_INFO), .imageType = VK_IMAGE_TYPE_2D,
         .format = VK_FORMAT_R8G8B8A8_UINT, .tiling = tiling[i], .extent = {W,H,1},
         .mipLevels = 1, .arrayLayers = N, .samples = VK_SAMPLE_COUNT_1_BIT,
         .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  VK_IMAGE_USAGE_STORAGE_BIT};
      CHECK(F(vkCreateImage)(dev, &ci, NULL, &img[i]));
      VkMemoryRequirements req;
      F(vkGetImageMemoryRequirements)(dev, img[i], &req);
      mem[i] = allocate(req, 0);
      CHECK(F(vkBindImageMemory)(dev, img[i], mem[i], 0));
      VkImageMemoryBarrier b = {T(IMAGE_MEMORY_BARRIER), .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
         .newLayout = GENERAL, .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = img[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, N}};
      F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &b);
      unsigned v = i ? 0xb6 : 0x49;
      VkClearColorValue clear = {.uint32 = {v,v,v,v}};
      F(vkCmdClearColorImage)(cmd, img[i], GENERAL, &clear, 1, &b.subresourceRange);
   }

   barrier(cmd, 0);
   VkBufferImageCopy upload = {offset(0,0,0,0), PITCH, ROWS, LAYERS(1,3), {5,7,0}, {133,37,1}};
   F(vkCmdCopyBufferToImage)(cmd, buf, img[0], GENERAL, 1, &upload);
   barrier(cmd, 0);
   VkImageCopy move = {LAYERS(1,3), {14,13,0}, LAYERS(2,3), {3,4,0}, {119,25,1}};
   F(vkCmdCopyImage)(cmd, img[0], GENERAL, img[1], GENERAL, 1, &move);
   barrier(cmd, 0);
   VkBufferImageCopy crop = {offset(3,0,0,0), PITCH, ROWS, LAYERS(2,3), {7,5,0}, {107,23,1}};
   F(vkCmdCopyImageToBuffer)(cmd, img[1], GENERAL, buf, 1, &crop);
   for (int i = 0; i < 2; i++) {
      VkBufferImageCopy full = {offset(i+1,0,0,0), PITCH, ROWS, LAYERS(0,N), {0,0,0}, {W,H,1}};
      F(vkCmdCopyImageToBuffer)(cmd, img[i], GENERAL, buf, 1, &full);
   }
   barrier(cmd, 1);
   CHECK(F(vkEndCommandBuffer)(cmd));
   VkSubmitInfo submit = {T(SUBMIT_INFO), .commandBufferCount = 1, .pCommandBuffers = &cmd};
   CHECK(F(vkQueueSubmit)(q, 1, &submit, VK_NULL_HANDLE));
   CHECK(F(vkQueueWaitIdle)(q));
   unsigned bad = 0;
   for (unsigned i = 0; i < SIZE; i++)
      if (mapped[i] != expected[i] && bad++ == 0)
         fprintf(stderr, "slot=%u byte=%u expected=%02x got=%02x\n",
                 i / SLOT, i % SLOT, expected[i], mapped[i]);
   printf("src=%s dst=%s bytes=%u bad_bytes=%u\n", mode & 1 ? "optimal" : "linear",
          mode & 2 ? "optimal" : "linear", (unsigned)SIZE, bad);
   for (int i = 0; i < 2; i++) {
      F(vkDestroyImage)(dev, img[i], NULL);
      F(vkFreeMemory)(dev, mem[i], NULL);
   }
   return bad != 0;
}

int
main(int argc, char **argv)
{
   if (argc != 2) { fprintf(stderr, "usage: %s driver.so\n", argv[0]); return 2; }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   get = dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get) get = dlsym(lib, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance create = get ? F(vkCreateInstance) : NULL;
#ifdef __ANDROID__
   hwvulkan_device_t *hal = NULL;
   if (!get) {
      hwvulkan_module_t *module = dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR);
      if (!module || module->common.methods->open(&module->common, HWVULKAN_DEVICE_0,
                                                  (hw_device_t **)&hal)) return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
#endif
   if (!get || !create) { fprintf(stderr, "missing Vulkan entry point\n"); return 1; }
   VkApplicationInfo app = {T(APPLICATION_INFO), .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {T(INSTANCE_CREATE_INFO), .pApplicationInfo = &app};
   CHECK(create(&ici, NULL, &instance));
   VkPhysicalDevice gpu;
   uint32_t n = 1;
   VkResult r = F(vkEnumeratePhysicalDevices)(instance, &n, &gpu);
   if (!n || (r != VK_SUCCESS && r != VK_INCOMPLETE)) return 1;
   F(vkGetPhysicalDeviceMemoryProperties)(gpu, &mp);
   VkQueueFamilyProperties families[32];
   n = 32;
   F(vkGetPhysicalDeviceQueueFamilyProperties)(gpu, &n, families);
   unsigned family = 0;
   while (family < n && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
   if (family == n) return 1;
   float priority = 0.5f;
   VkDeviceQueueCreateInfo qci = {T(DEVICE_QUEUE_CREATE_INFO), .queueFamilyIndex = family,
      .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo dci = {T(DEVICE_CREATE_INFO), .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   CHECK(F(vkCreateDevice)(gpu, &dci, NULL, &dev));
   VkQueue q;
   F(vkGetDeviceQueue)(dev, family, 0, &q);
   VkCommandPool pool;
   VkCommandPoolCreateInfo pci = {T(COMMAND_POOL_CREATE_INFO), .queueFamilyIndex = family,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   CHECK(F(vkCreateCommandPool)(dev, &pci, NULL, &pool));
   VkCommandBuffer cmd;
   VkCommandBufferAllocateInfo cai = {T(COMMAND_BUFFER_ALLOCATE_INFO), .commandPool = pool,
      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   CHECK(F(vkAllocateCommandBuffers)(dev, &cai, &cmd));
   VkBuffer buf;
   VkBufferCreateInfo bci = {T(BUFFER_CREATE_INFO), .size = SIZE,
      .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   CHECK(F(vkCreateBuffer)(dev, &bci, NULL, &buf));
   VkMemoryRequirements req;
   F(vkGetBufferMemoryRequirements)(dev, buf, &req);
   VkDeviceMemory mem = allocate(req, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
   CHECK(F(vkBindBufferMemory)(dev, buf, mem, 0));
   void *mapped;
   CHECK(F(vkMapMemory)(dev, mem, 0, SIZE, 0, &mapped));
   int failed = 0;
   for (unsigned mode = 0; mode < 4; mode++)
      failed |= run(cmd, q, buf, mapped, mode);
   F(vkUnmapMemory)(dev, mem);
   F(vkDestroyBuffer)(dev, buf, NULL);
   F(vkFreeMemory)(dev, mem, NULL);
   F(vkDestroyCommandPool)(dev, pool, NULL);
   F(vkDestroyDevice)(dev, NULL);
   F(vkDestroyInstance)(instance, NULL);
#ifdef __ANDROID__
   if (hal) hal->common.close(&hal->common);
#endif
   dlclose(lib);
   return failed;
}
