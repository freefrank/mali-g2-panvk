/* vkCmdCopyImage timing between two optimal-tiling colour images (AFBC on panvk when the usage
 * allows it), the way Lost Odyssey Recomp copies render targets each frame.
 *
 * usage: vulkan_copybench driver.so src_w src_h dst_w dst_h [copies [frames]]
 *   env COPYBENCH_FORMAT (VkFormat, default 97 = R16G16B16A16_SFLOAT)
 *   env COPYBENCH_BARRIER=1: transfer->transfer barrier between copies (default 1)
 *   env COPYBENCH_PATTERN: 0 noise (default), 1 smooth gradient, 2 one colour (RGBA16F only for 1 and 2)
 *   env COPYBENCH_VERIFY=1: read both images back afterwards and count the rows of the destination
 *   that differ from the source, plus source rows that differ from the upload (bad_rows=)
 * Copies the dst_w x dst_h region at (0,0) of the source; the source holds noise uploaded once.
 * Output: COPYBENCH ... per_copy_us=<median over frames>
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

static int
compare_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;
   return (x > y) - (x < y);
}

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits,
            VkMemoryPropertyFlags flags)
{
   for (uint32_t i = 0; i < mp->memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp->memoryTypes[i].propertyFlags & flags) == flags)
         return i;
   fprintf(stderr, "no memory type\n");
   exit(1);
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 6) {
      fprintf(stderr, "usage: %s driver src_w src_h dst_w dst_h [copies [frames]]\n", argv[0]);
      return 2;
   }
   uint32_t sw = strtoul(argv[2], NULL, 10), sh = strtoul(argv[3], NULL, 10);
   uint32_t dw = strtoul(argv[4], NULL, 10), dh = strtoul(argv[5], NULL, 10);
   uint32_t copies = argc > 6 ? strtoul(argv[6], NULL, 10) : 8;
   uint32_t frames = argc > 7 ? strtoul(argv[7], NULL, 10) : 15;
   VkFormat format = getenv("COPYBENCH_FORMAT") ? strtoul(getenv("COPYBENCH_FORMAT"), NULL, 10) :
      VK_FORMAT_R16G16B16A16_SFLOAT;
   int barrier = getenv("COPYBENCH_BARRIER") ? atoi(getenv("COPYBENCH_BARRIER")) : 1;
   int pattern = getenv("COPYBENCH_PATTERN") ? atoi(getenv("COPYBENCH_PATTERN")) : 0;
   const char *layout = getenv("COPYBENCH_LAYOUT");
   if (layout && strcmp(layout, "tiled") && strcmp(layout, "linear")) {
      fprintf(stderr, "COPYBENCH_LAYOUT must be tiled or linear\n");
      return 2;
   }
   uint32_t bpp = format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8 :
      format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : 4;
   if (!sw || !sh || dw > sw || dh > sh || !dw || !dh || !copies || copies > 64 || !frames ||
       frames > 100)
      return 2;

   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(library, "vk_icdGetInstanceProcAddr");
   if (!get) get = dlsym(library, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance create = NULL;
   if (!get) {
      hwvulkan_module_t *module = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      hwvulkan_device_t *hal = NULL;
      if (!module || module->common.methods->open(&module->common, HWVULKAN_DEVICE_0,
                                                 (hw_device_t **)&hal))
         return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create) create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "g2_copybench", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &app};
   VkInstance instance;
   CHECK(create(&ici, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices); LOAD(vkGetPhysicalDeviceMemoryProperties);
   LOAD(vkGetPhysicalDeviceProperties); LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
   LOAD(vkCreateDevice); LOAD(vkGetDeviceQueue); LOAD(vkCreateBuffer);
   LOAD(vkGetBufferMemoryRequirements); LOAD(vkAllocateMemory); LOAD(vkBindBufferMemory);
   LOAD(vkMapMemory); LOAD(vkCreateImage); LOAD(vkGetImageMemoryRequirements);
   LOAD(vkBindImageMemory); LOAD(vkCreateCommandPool); LOAD(vkAllocateCommandBuffers);
   LOAD(vkBeginCommandBuffer); LOAD(vkEndCommandBuffer); LOAD(vkResetCommandBuffer);
   LOAD(vkCmdPipelineBarrier); LOAD(vkCmdCopyBufferToImage); LOAD(vkCmdCopyImage);
   LOAD(vkQueueSubmit); LOAD(vkQueueWaitIdle); LOAD(vkCreateQueryPool);
   LOAD(vkGetQueryPoolResults); LOAD(vkCmdResetQueryPool); LOAD(vkCmdWriteTimestamp);
   LOAD(vkDestroyDevice); LOAD(vkDestroyInstance); LOAD(vkCmdCopyImageToBuffer);

   uint32_t count = 1;
   VkPhysicalDevice physical;
   CHECK(vkEnumeratePhysicalDevices(instance, &count, &physical));
   if (!count) return 1;
   uint32_t family_count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, NULL);
   VkQueueFamilyProperties families[16];
   if (family_count > 16) family_count = 16;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &family_count, families);
   uint32_t family = 0;
   while (family < family_count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT))
      family++;
   if (family == family_count) return 1;
   float priority = 1;
   VkDeviceQueueCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo dci = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qci};
   VkDevice device;
   CHECK(vkCreateDevice(physical, &dci, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(physical, &props);

   /* Images like a render target that is also copied and sampled. */
   VkImage images[2];
   uint32_t ext[2][2] = {{sw, sh}, {dw, dh}};
   for (unsigned i = 0; i < 2; i++) {
      VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D, .format = format,
         .extent = {ext[i][0], ext[i][1], 1}, .mipLevels = 1, .arrayLayers = 1,
         .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                  VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
      if (layout) {
         ii.tiling = !strcmp(layout, "linear") ? VK_IMAGE_TILING_LINEAR : VK_IMAGE_TILING_OPTIMAL;
         ii.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                    VK_IMAGE_USAGE_STORAGE_BIT;
      }
      CHECK(vkCreateImage(device, &ii, NULL, &images[i]));
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(device, images[i], &req);
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size,
         .memoryTypeIndex = memory_type(&mp, req.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      VkDeviceMemory mem;
      CHECK(vkAllocateMemory(device, &ai, NULL, &mem));
      CHECK(vkBindImageMemory(device, images[i], mem, 0));
   }

   /* Noise in the source so AFBC does not collapse it to solid blocks. */
   VkDeviceSize upload_size = (VkDeviceSize)sw * sh * bpp;
   VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = upload_size, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT};
   VkBuffer upload;
   CHECK(vkCreateBuffer(device, &bi, NULL, &upload));
   VkMemoryRequirements breq;
   vkGetBufferMemoryRequirements(device, upload, &breq);
   VkMemoryAllocateInfo bai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = breq.size,
      .memoryTypeIndex = memory_type(&mp, breq.memoryTypeBits,
                                     VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                     VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
   VkDeviceMemory bmem;
   CHECK(vkAllocateMemory(device, &bai, NULL, &bmem));
   CHECK(vkBindBufferMemory(device, upload, bmem, 0));
   uint16_t *data;
   CHECK(vkMapMemory(device, bmem, 0, upload_size, 0, (void **)&data));
   uint32_t seed = 12345;
   for (VkDeviceSize i = 0; i < upload_size / 2; i++) {
      seed = seed * 1103515245u + 12345u;
      /* Half floats in [0.25, 1) with random mantissas. */
      data[i] = bpp == 8 ? (uint16_t)(0x3400 | ((seed >> 16) & 0x7ff)) : (uint16_t)(seed >> 16);
      if (bpp == 8 && pattern) {
         /* Smooth: each channel steps by one mantissa unit every few pixels, like a sky or a fog
          * gradient. One colour: every texel the same. */
         uint32_t px = i / 4, x = px % sw, y = px / sw, c = i % 4;
         data[i] = pattern == 1 ? (uint16_t)(0x3800 | ((x / 4 + y / 4 + c * 64) & 0x3ff)) : 0x3a00;
      }
   }

   VkCommandPoolCreateInfo pci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   VkCommandPool pool;
   CHECK(vkCreateCommandPool(device, &pci, NULL, &pool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cai, &cmd));
   VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   VkQueryPool qp;
   CHECK(vkCreateQueryPool(device, &qpi, NULL, &qp));
   VkCommandBufferBeginInfo cbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
      .pCommandBuffers = &cmd};
   VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};

   CHECK(vkBeginCommandBuffer(cmd, &cbi));
   VkImageMemoryBarrier to_dst[2];
   for (unsigned i = 0; i < 2; i++)
      to_dst[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[i],
         .subresourceRange = range};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 2, to_dst);
   VkBufferImageCopy bic = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageExtent = {sw, sh, 1}};
   vkCmdCopyBufferToImage(cmd, upload, images[0], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bic);
   VkImageMemoryBarrier to_src = to_dst[0];
   to_src.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
   to_src.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
   to_src.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
   to_src.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 0, NULL, 0, NULL, 1, &to_src);
   CHECK(vkEndCommandBuffer(cmd));
   CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
   CHECK(vkQueueWaitIdle(queue));

   VkImageCopy region = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {dw, dh, 1}};
   VkMemoryBarrier ww = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};
   double samples[100];
   struct timespec start, end;
   if (layout) clock_gettime(CLOCK_MONOTONIC_RAW, &start);
   for (uint32_t f = 0; f < frames; f++) {
      CHECK(vkResetCommandBuffer(cmd, 0));
      CHECK(vkBeginCommandBuffer(cmd, &cbi));
      vkCmdResetQueryPool(cmd, qp, 0, 2);
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
      for (uint32_t c = 0; c < copies; c++) {
         if (c && barrier)
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &ww, 0, NULL, 0, NULL);
         vkCmdCopyImage(cmd, images[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[1],
                        VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
      }
      vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
      CHECK(vkEndCommandBuffer(cmd));
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      uint64_t ts[2];
      CHECK(vkGetQueryPoolResults(device, qp, 0, 2, sizeof(ts), ts, 8,
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      samples[f] = (double)(ts[1] - ts[0]) * props.limits.timestampPeriod / 1000.0 / copies;
   }
   if (layout) clock_gettime(CLOCK_MONOTONIC_RAW, &end);
   long bad = -1;
   if (getenv("COPYBENCH_VERIFY") && atoi(getenv("COPYBENCH_VERIFY"))) {
      VkDeviceSize rb_size = ((VkDeviceSize)sw * sh + (VkDeviceSize)dw * dh) * bpp;
      VkBufferCreateInfo rbi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = rb_size, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
      VkBuffer rb;
      CHECK(vkCreateBuffer(device, &rbi, NULL, &rb));
      VkMemoryRequirements rreq;
      vkGetBufferMemoryRequirements(device, rb, &rreq);
      VkMemoryAllocateInfo rai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = rreq.size,
         .memoryTypeIndex = memory_type(&mp, rreq.memoryTypeBits,
                                        VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT |
                                        VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      VkDeviceMemory rmem;
      CHECK(vkAllocateMemory(device, &rai, NULL, &rmem));
      CHECK(vkBindBufferMemory(device, rb, rmem, 0));
      uint8_t *rbm;
      CHECK(vkMapMemory(device, rmem, 0, rb_size, 0, (void **)&rbm));
      CHECK(vkResetCommandBuffer(cmd, 0));
      CHECK(vkBeginCommandBuffer(cmd, &cbi));
      VkImageMemoryBarrier rd = to_dst[1];
      rd.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      rd.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
      rd.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
      rd.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                           0, 0, NULL, 0, NULL, 1, &rd);
      VkBufferImageCopy r0 = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {sw, sh, 1}};
      VkBufferImageCopy r1 = {.bufferOffset = (VkDeviceSize)sw * sh * bpp,
         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {dw, dh, 1}};
      vkCmdCopyImageToBuffer(cmd, images[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r0);
      vkCmdCopyImageToBuffer(cmd, images[1], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb, 1, &r1);
      VkMemoryBarrier hr = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                           &hr, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      bad = 0;
      const uint8_t *rs = rbm, *rdst = rbm + (size_t)sw * sh * bpp;
      for (uint32_t y = 0; y < dh; y++)
         bad += memcmp(rs + (size_t)y * sw * bpp, rdst + (size_t)y * dw * bpp, (size_t)dw * bpp) != 0;
      /* Also the source against what was uploaded. */
      for (uint32_t y = 0; y < sh; y++)
         bad += memcmp(rs + (size_t)y * sw * bpp, (const uint8_t *)data + (size_t)y * sw * bpp,
                       (size_t)sw * bpp) != 0;
   }
   qsort(samples, frames, sizeof(double), compare_double);
   double mpix = (double)dw * dh / 1e6;
   printf("COPYBENCH src=%ux%u dst=%ux%u format=%u copies=%u frames=%u barrier=%d "
          "pattern=%d per_copy_us=%.1f min_us=%.1f gpix_s=%.2f bad_rows=%ld\n",
          sw, sh, dw, dh, format, copies, frames, barrier, pattern, samples[frames / 2], samples[0],
          mpix / samples[frames / 2] * 1e3, bad);
   if (layout)
      printf("COPYWINDOW layout=%s start_raw_ns=%lld end_raw_ns=%lld\n", layout,
             start.tv_sec * 1000000000LL + start.tv_nsec, end.tv_sec * 1000000000LL + end.tv_nsec);
   vkDestroyDevice(device, NULL);
   vkDestroyInstance(instance, NULL);
   return bad > 0;
}
