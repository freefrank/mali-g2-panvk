/* DroidDeck linear display-buffer import test. Parent supplies an unused
 * RGBA8 dma-buf. No swapchain is attached and no frame is presented. */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

int main(int argc, char **argv)
{
   if (argc != 2)
      return 2;
   const int fd = STDIN_FILENO;
   struct stat before, after;
   if (fstat(fd, &before) || lseek(fd, 0, SEEK_END) != 1280 * 720 * 4)
      return 1;
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get)
      return 1;
   VkInstance instance = NULL;
   LOAD(vkCreateInstance);
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "display_probe", .apiVersion = VK_API_VERSION_1_1};
   CHECK(vkCreateInstance(&(VkInstanceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app}, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkCreateDevice);
   LOAD(vkCreateImage);
   LOAD(vkGetImageSubresourceLayout);
   LOAD(vkGetImageMemoryRequirements);
   LOAD(vkGetMemoryFdPropertiesKHR);
   LOAD(vkAllocateMemory);
   LOAD(vkBindImageMemory);
   LOAD(vkGetMemoryFdKHR);
   LOAD(vkGetDeviceQueue);
   LOAD(vkCreateCommandPool);
   LOAD(vkAllocateCommandBuffers);
   LOAD(vkBeginCommandBuffer);
   LOAD(vkCmdPipelineBarrier);
   LOAD(vkCmdClearColorImage);
   LOAD(vkEndCommandBuffer);
   LOAD(vkQueueSubmit);
   LOAD(vkQueueWaitIdle);
   LOAD(vkDestroyCommandPool);
   LOAD(vkDestroyImage);
   LOAD(vkFreeMemory);
   LOAD(vkDestroyDevice);
   LOAD(vkDestroyInstance);
   VkPhysicalDevice phys;
   uint32_t count = 1;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, &phys));
   if (!count) return 1;
   float priority = 1;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueCount = 1, .pQueuePriorities = &priority};
   const char *extensions[] = {"VK_KHR_external_memory_fd", "VK_EXT_external_memory_dma_buf",
      "VK_EXT_image_drm_format_modifier", "VK_KHR_image_format_list"};
   VkDevice dev;
   CHECK(vkCreateDevice(phys, &(VkDeviceCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .enabledExtensionCount = 4,
      .ppEnabledExtensionNames = extensions}, NULL, &dev));
   const VkExternalMemoryHandleTypeFlagBits type = VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT;
   uint64_t linear = 0;
   VkImageDrmFormatModifierListCreateInfoEXT mod = {
      VK_STRUCTURE_TYPE_IMAGE_DRM_FORMAT_MODIFIER_LIST_CREATE_INFO_EXT, NULL, 1, &linear};
   VkExternalMemoryImageCreateInfo ext = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO, &mod, type};
   VkImage img;
   CHECK(vkCreateImage(dev, &(VkImageCreateInfo){
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .pNext = &ext, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R8G8B8A8_UNORM, .extent = {1280, 720, 1}, .mipLevels = 1,
      .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_DRM_FORMAT_MODIFIER_EXT,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT}, NULL, &img));
   VkMemoryRequirements req;
   vkGetImageMemoryRequirements(dev, img, &req);
   VkSubresourceLayout layout;
   vkGetImageSubresourceLayout(dev, img,
      &(VkImageSubresource){VK_IMAGE_ASPECT_MEMORY_PLANE_0_BIT_EXT, 0, 0}, &layout);
   printf("size=%llu stride=%llu offset=%llu\n", (unsigned long long)req.size,
          (unsigned long long)layout.rowPitch, (unsigned long long)layout.offset);
   if (req.size != 1280 * 720 * 4 || layout.rowPitch != 5120 || layout.offset)
      return 1;
   VkMemoryFdPropertiesKHR props = {.sType = VK_STRUCTURE_TYPE_MEMORY_FD_PROPERTIES_KHR};
   CHECK(vkGetMemoryFdPropertiesKHR(dev, type, fd, &props));
   uint32_t types = props.memoryTypeBits & req.memoryTypeBits;
   if (!types) return 1;
   VkExportMemoryAllocateInfo exp = {VK_STRUCTURE_TYPE_EXPORT_MEMORY_ALLOCATE_INFO, NULL, type};
   VkMemoryDedicatedAllocateInfo ded = {VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO, &exp, img, NULL};
   VkImportMemoryFdInfoKHR imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_FD_INFO_KHR, &ded, type, fd};
   VkDeviceMemory mem;
   CHECK(vkAllocateMemory(dev, &(VkMemoryAllocateInfo){
      VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &imp, req.size, __builtin_ctz(types)}, NULL, &mem));
   CHECK(vkBindImageMemory(dev, img, mem, 0));
   int out;
   CHECK(vkGetMemoryFdKHR(dev, &(VkMemoryGetFdInfoKHR){
      VK_STRUCTURE_TYPE_MEMORY_GET_FD_INFO_KHR, NULL, mem, type}, &out));
   if (fstat(out, &after) || before.st_dev != after.st_dev || before.st_ino != after.st_ino)
      return 1;
   close(out);

   VkQueue queue;
   vkGetDeviceQueue(dev, 0, 0, &queue);
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(dev, &(VkCommandPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}, NULL, &pool));
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(dev, &(VkCommandBufferAllocateInfo){
      VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, NULL, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1}, &cmd));
   CHECK(vkBeginCommandBuffer(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
   VkImageMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
      .image = img, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
   vkCmdClearColorImage(cmd, img, barrier.newLayout, &(VkClearColorValue){{1, 0, 0, 1}},
                        1, &barrier.subresourceRange);
   barrier.oldLayout = barrier.newLayout;
   barrier.newLayout = VK_IMAGE_LAYOUT_GENERAL;
   barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                        0, 0, NULL, 0, NULL, 1, &barrier);
   CHECK(vkEndCommandBuffer(cmd));
   CHECK(vkQueueSubmit(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(queue));
   vkDestroyCommandPool(dev, pool, NULL);
   vkDestroyImage(dev, img, NULL);
   vkFreeMemory(dev, mem, NULL);
   vkDestroyDevice(dev, NULL);
   vkDestroyInstance(instance, NULL);
   puts("same dma-buf, clear complete");
   return 0;
}
