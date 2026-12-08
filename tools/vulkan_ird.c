/* Ordering between render passes that touch the same image through a fragment-only barrier,
 * read back and checked on the host. Used to validate dropping the fragment self-drain for
 * fragment->fragment barriers (vendor relies on IRD region tracking instead).
 *
 * usage: vulkan_ird <driver.so> [w] [h] [iters] [mode] [work]
 *   mode 0 (read after write): X <- write(k), barrier, Y[i] <- mirror(X), barrier; work slows
 *          the writer. mode 1 (write after read): Y[i] <- mirror(X) (work slows the reader),
 *          barrier, X <- write(k + 1), barrier. mode 2: like mode 1 with a trivial pass to a
 *          spare image between the read and the barrier (two jobs in flight at the barrier).
 *   IRD_BARRIER=none drops the barriers (the test should then fail), =totk (default) records the
 *   pair TOTKDroid uses: ALL_COMMANDS -> fragment stages memory, then fragment -> fragment
 *   attachment write -> shader read. IRD_BARRIER=full uses ALL_COMMANDS -> ALL_COMMANDS,
 *   =lor2 the pair Lost Odyssey 1.2 records between passes (destination includes TRANSFER).
 * Prints IRD_RESULT mode=.. iters=.. bad=<pixels> first_bad=.. gpu_us=<per iteration>.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ird_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define MAX_Y 8

struct params { uint32_t k, work, w, h; };

static uint32_t
hash(uint32_t v)
{
   v ^= v >> 16; v *= 0x7feb352du; v ^= v >> 15; v *= 0x846ca68bu; v ^= v >> 16;
   return v;
}

static uint32_t
written(uint32_t x, uint32_t y, uint32_t k, uint32_t work)
{
   uint32_t v = hash(x * 0x9e3779b1u ^ y * 0x85ebca77u ^ k * 0xc2b2ae3du);
   for (uint32_t i = 0; i < work; i++)
      v = hash(v);
   return v;
}

static int
sentinel(uint32_t x, uint32_t y, uint32_t work)
{
   uint32_t v = x * 0x27d4eb2fu ^ y;
   for (uint32_t i = 0; i < work; i++)
      v = hash(v);
   return work != 0 && v == 0x9e3779b9u;
}

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp->memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp->memoryTypes[t].propertyFlags & want) == want)
         return t;
   return 0;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 2)
      return 2;
   uint32_t w = argc > 2 ? strtoul(argv[2], NULL, 10) : 1920;
   uint32_t h = argc > 3 ? strtoul(argv[3], NULL, 10) : 1080;
   uint32_t iters = argc > 4 ? strtoul(argv[4], NULL, 10) : 8;
   uint32_t mode = argc > 5 ? strtoul(argv[5], NULL, 10) : 0;
   uint32_t work = argc > 6 ? strtoul(argv[6], NULL, 10) : 64;
   if (iters < 1) iters = 1;
   if (iters > MAX_Y) iters = MAX_Y;
   const char *barrier = getenv("IRD_BARRIER") ? getenv("IRD_BARRIER") : "totk";

   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(library, "vk_icdGetInstanceProcAddr");
   PFN_vkCreateInstance create = NULL;
   if (!get) {
      hwvulkan_device_t *hal = NULL;
      hwvulkan_module_t *module = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      if (!module || module->common.methods->open(&module->common, HWVULKAN_DEVICE_0,
                                                 (hw_device_t **)&hal))
         return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create)
      create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   VkApplicationInfo application = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "g2_ird", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application};
   VkInstance instance;
   CHECK(create(&instance_info, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkGetPhysicalDeviceProperties);
   LOAD(vkGetPhysicalDeviceMemoryProperties);
   LOAD(vkCreateDevice);
   LOAD(vkGetDeviceProcAddr);
   PFN_vkGetDeviceProcAddr get_dev = vkGetDeviceProcAddr;
   uint32_t n = 1;
   VkPhysicalDevice physical;
   CHECK(vkEnumeratePhysicalDevices(instance, &n, &physical));
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(physical, &props);
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
   VkDevice device;
   CHECK(vkCreateDevice(physical, &device_info, NULL, &device));

   DLOAD(vkGetDeviceQueue); DLOAD(vkCreateBuffer); DLOAD(vkGetBufferMemoryRequirements);
   DLOAD(vkAllocateMemory); DLOAD(vkBindBufferMemory); DLOAD(vkMapMemory);
   DLOAD(vkCreateImage); DLOAD(vkGetImageMemoryRequirements); DLOAD(vkBindImageMemory);
   DLOAD(vkCreateImageView); DLOAD(vkCreateSampler); DLOAD(vkCreateShaderModule);
   DLOAD(vkCreateDescriptorSetLayout); DLOAD(vkCreatePipelineLayout);
   DLOAD(vkCreateGraphicsPipelines); DLOAD(vkCreateRenderPass); DLOAD(vkCreateFramebuffer);
   DLOAD(vkCreateDescriptorPool); DLOAD(vkAllocateDescriptorSets);
   DLOAD(vkUpdateDescriptorSets); DLOAD(vkCreateCommandPool); DLOAD(vkAllocateCommandBuffers);
   DLOAD(vkBeginCommandBuffer); DLOAD(vkEndCommandBuffer); DLOAD(vkCmdBindPipeline);
   DLOAD(vkCmdBindDescriptorSets); DLOAD(vkCmdPushConstants); DLOAD(vkCmdBeginRenderPass);
   DLOAD(vkCmdEndRenderPass); DLOAD(vkCmdDraw); DLOAD(vkCmdSetViewport); DLOAD(vkCmdSetScissor);
   DLOAD(vkCmdPipelineBarrier); DLOAD(vkCmdCopyImageToBuffer); DLOAD(vkCmdWriteTimestamp);
   DLOAD(vkCmdResetQueryPool); DLOAD(vkCreateQueryPool); DLOAD(vkGetQueryPoolResults);
   DLOAD(vkCreateFence); DLOAD(vkQueueSubmit); DLOAD(vkWaitForFences);

   /* Images: X and Y[0..iters-1], RGBA8, optimal tiling (AFBC where the driver picks it). */
   const uint32_t count = (mode == 2 ? 2 : 1) + iters;
   VkImage images[2 + MAX_Y];
   VkImageView views[2 + MAX_Y];
   VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
      .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
               VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
   for (uint32_t i = 0; i < count; i++) {
      CHECK(vkCreateImage(device, &ii, NULL, &images[i]));
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(device, images[i], &req);
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size,
         .memoryTypeIndex = memory_type(&mp, req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      VkDeviceMemory mem;
      CHECK(vkAllocateMemory(device, &ai, NULL, &mem));
      CHECK(vkBindImageMemory(device, images[i], mem, 0));
      VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = ii.format,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      CHECK(vkCreateImageView(device, &vi, NULL, &views[i]));
   }
   const VkDeviceSize image_bytes = (VkDeviceSize)w * h * 4;
   VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = image_bytes * iters, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkBuffer readback;
   CHECK(vkCreateBuffer(device, &bi, NULL, &readback));
   VkMemoryRequirements breq;
   vkGetBufferMemoryRequirements(device, readback, &breq);
   VkMemoryAllocateInfo bai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = breq.size,
      .memoryTypeIndex = memory_type(&mp, breq.memoryTypeBits,
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
   VkDeviceMemory bmem;
   CHECK(vkAllocateMemory(device, &bai, NULL, &bmem));
   CHECK(vkBindBufferMemory(device, readback, bmem, 0));
   uint8_t *mapped;
   CHECK(vkMapMemory(device, bmem, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));

   VkAttachmentDescription att = {.format = ii.format, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_GENERAL};
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &ref};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass rp;
   CHECK(vkCreateRenderPass(device, &rpi, NULL, &rp));
   VkFramebuffer fbs[2 + MAX_Y];
   for (uint32_t i = 0; i < count; i++) {
      VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = rp, .attachmentCount = 1, .pAttachments = &views[i],
         .width = w, .height = h, .layers = 1};
      CHECK(vkCreateFramebuffer(device, &fi, NULL, &fbs[i]));
   }

   VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_NEAREST, .minFilter = VK_FILTER_NEAREST,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   VkSampler sampler;
   CHECK(vkCreateSampler(device, &sci, NULL, &sampler));
   VkDescriptorSetLayoutBinding binding = {.binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
   VkDescriptorSetLayoutCreateInfo dsli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding};
   VkDescriptorSetLayout dsl;
   CHECK(vkCreateDescriptorSetLayout(device, &dsli, NULL, &dsl));
   VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct params)};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &dsl, .pushConstantRangeCount = 1,
      .pPushConstantRanges = &pcr};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1};
   VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
   VkDescriptorPool pool;
   CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
   VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl};
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(device, &dsai, &set));
   VkDescriptorImageInfo dii = {.sampler = sampler, .imageView = views[0],
      .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
   VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
      .pImageInfo = &dii};
   vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);

   const uint32_t *codes[3] = {ird_vert_spv, ird_write_spv, ird_read_spv};
   const size_t sizes[3] = {sizeof(ird_vert_spv), sizeof(ird_write_spv), sizeof(ird_read_spv)};
   VkShaderModule modules[3];
   for (int i = 0; i < 3; i++) {
      VkShaderModuleCreateInfo mi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = sizes[i], .pCode = codes[i]};
      CHECK(vkCreateShaderModule(device, &mi, NULL, &modules[i]));
   }
   VkPipeline pipes[2];
   for (int i = 0; i < 2; i++) {
      VkPipelineShaderStageCreateInfo stages[2] = {
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = modules[0], .pName = "main"},
         {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
          .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = modules[1 + i], .pName = "main"}};
      VkPipelineVertexInputStateCreateInfo vis = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
      VkPipelineInputAssemblyStateCreateInfo ias = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
         .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
      VkPipelineViewportStateCreateInfo vps = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
         .viewportCount = 1, .scissorCount = 1};
      VkPipelineRasterizationStateCreateInfo rs = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
         .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.0f};
      VkPipelineMultisampleStateCreateInfo ms = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
         .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
      VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
      VkPipelineColorBlendStateCreateInfo cbs = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
         .attachmentCount = 1, .pAttachments = &cba};
      VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
      VkPipelineDynamicStateCreateInfo ds = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
         .dynamicStateCount = 2, .pDynamicStates = dyn};
      VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
         .stageCount = 2, .pStages = stages, .pVertexInputState = &vis,
         .pInputAssemblyState = &ias, .pViewportState = &vps, .pRasterizationState = &rs,
         .pMultisampleState = &ms, .pColorBlendState = &cbs, .pDynamicState = &ds,
         .layout = layout, .renderPass = rp};
      CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipes[i]));
   }

   VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   VkQueryPool qp;
   CHECK(vkCreateQueryPool(device, &qpi, NULL, &qp));
   VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   VkCommandPool cp;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &cp));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
   VkCommandBufferBeginInfo cbbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   CHECK(vkBeginCommandBuffer(cmd, &cbbi));
   vkCmdResetQueryPool(cmd, qp, 0, 2);

   VkImageMemoryBarrier to_general[2 + MAX_Y];
   for (uint32_t i = 0; i < count; i++)
      to_general[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = images[i],
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                        0, 0, NULL, 0, NULL, count, to_general);

   const VkPipelineStageFlags frag = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
      VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
   VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
   VkRect2D sc = {{0, 0}, {w, h}};

#define BARRIER() do { \
   if (!strcmp(barrier, "totk")) { \
      VkMemoryBarrier all = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, \
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, \
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT}; \
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, frag, 0, 1, &all, 0, NULL, 0, NULL); \
      VkMemoryBarrier a2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, \
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, \
         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | \
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | \
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT}; \
      vkCmdPipelineBarrier(cmd, frag, frag, 0, 1, &a2, 0, NULL, 0, NULL); \
   } else if (!strcmp(barrier, "lor2")) { \
      /* Lost Odyssey 1.2 between passes; TRANSFER in the destination makes other subqueues \
       * wait on the fragment one. */ \
      const VkPipelineStageFlags att = VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | \
         VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT; \
      const VkPipelineStageFlags rd = att | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | \
         VK_PIPELINE_STAGE_TRANSFER_BIT; \
      const VkAccessFlags rw = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | \
         VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT; \
      VkMemoryBarrier b1 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, \
         .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT, \
         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | rw | VK_ACCESS_TRANSFER_READ_BIT}; \
      vkCmdPipelineBarrier(cmd, att, rd, 0, 1, &b1, 0, NULL, 0, NULL); \
      VkMemoryBarrier b2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, \
         .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | \
            VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT, \
         .dstAccessMask = rw}; \
      vkCmdPipelineBarrier(cmd, rd, att, 0, 1, &b2, 0, NULL, 0, NULL); \
   } else if (!strcmp(barrier, "full")) { \
      VkMemoryBarrier all = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, \
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, \
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT}; \
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, \
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &all, 0, NULL, 0, NULL); \
   } } while (0)

#define PASS(target, pipe, kk, wk) do { \
   VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, \
      .renderPass = rp, .framebuffer = fbs[target], .renderArea = sc}; \
   vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE); \
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipes[pipe]); \
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL); \
   vkCmdSetViewport(cmd, 0, 1, &vp); vkCmdSetScissor(cmd, 0, 1, &sc); \
   struct params p = {(kk), (wk), w, h}; \
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p); \
   vkCmdDraw(cmd, 3, 1, 0, 0); \
   vkCmdEndRenderPass(cmd); } while (0)

   if (mode != 0) {
      PASS(0, 0, 1, 0);
      VkMemoryBarrier first = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &first, 0, NULL, 0, NULL);
   }
   vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, 0);
   for (uint32_t i = 0; i < iters; i++) {
      if (mode == 0) {
         PASS(0, 0, i + 1, work);
         BARRIER();
         PASS(1 + i, 1, 0, 0);
         BARRIER();
      } else {
         PASS(1 + i, 1, 0, work);
         if (mode == 2)
            PASS(1 + iters, 0, 99, 0);
         BARRIER();
         PASS(0, 0, i + 2, 0);
         BARRIER();
      }
   }
   vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
   VkMemoryBarrier to_copy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                        0, 1, &to_copy, 0, NULL, 0, NULL);
   for (uint32_t i = 0; i < iters; i++) {
      VkBufferImageCopy region = {.bufferOffset = image_bytes * i,
         .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
      vkCmdCopyImageToBuffer(cmd, images[1 + i], VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
   }
   VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                        0, 1, &to_host, 0, NULL, 0, NULL);
   CHECK(vkEndCommandBuffer(cmd));

   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fci, NULL, &fence));
   VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
      .pCommandBuffers = &cmd};
   CHECK(vkQueueSubmit(queue, 1, &si, fence));
   CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(30000000000)));
   uint64_t ts[2];
   CHECK(vkGetQueryPoolResults(device, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                               VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));

   uint64_t bad = 0;
   long first_bad = -1;
   for (uint32_t i = 0; i < iters; i++) {
      const uint32_t *px = (const uint32_t *)(mapped + image_bytes * i);
      /* mode 0: Y[i] mirrors X written with k = i + 1 and `work` rounds.
       * mode 1: Y[i] mirrors X as written before it, k = i + 1, 0 rounds. */
      const uint32_t kk = i + 1, wk = mode == 0 ? work : 0;
      for (uint32_t y = 0; y < h; y++)
         for (uint32_t x = 0; x < w; x++) {
            uint32_t want = written(w - 1 - x, h - 1 - y, kk, wk);
            if (mode != 0 && sentinel(x, y, work))
               want = 0;
            if (px[(size_t)y * w + x] != want) {
               if (first_bad < 0)
                  first_bad = (long)i * 100000000L + (long)y * 10000 + x;
               bad++;
            }
         }
   }
   double gpu_us = (double)(ts[1] - ts[0]) * props.limits.timestampPeriod / 1000.0 / iters;
   printf("IRD_RESULT dev=%s barrier=%s mode=%u %ux%u iters=%u work=%u bad=%llu first_bad=%ld "
          "gpu_us=%.1f\n", props.deviceName, barrier, mode, w, h, iters, work,
          (unsigned long long)bad, first_bad, gpu_us);
   return bad != 0;
}
