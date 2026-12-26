/* Conservative fragment depth, including directions in which an early test is invalid.
 * usage: vulkan_zs driver.so [layout|-1] [compare|-1] [flags|-1] [iterations]
 * Build with ZS_DERIV=1 to write depth before demote and check fine derivatives
 * afterwards. A mismatch flips bit 31 (X) or 30 (Y) of the expected color.
 * layout: 0 arbitrary, 1 unchanged, 2 greater, 3 less. compare uses VkCompareOp (0..7).
 * flags: 0 normal, 1 no depth write, 2 discard, 4 increment stencil on depth failure,
 * 8 increment stencil on stencil failure, 16 enable zero depth bias, 32 occlusion query,
 * 64 increment stencil on pass, 128 disable depth testing, 256 SSBO atomic before discard,
 * 512 depth clamp to [0.25,0.75], 1024 clamp to [0,0.5], 2048 clamp to [0.5,1].
 * 4096 stencil EQUAL against the original 0x20, no stencil writes (4224 disables depth).
 * Clamp cases use a depth offset of 0.5 to cross the viewport bounds. Flags may be combined.
 * Defaults sweep every layout and compare with separate and combined cases, twice.
 * ZS_TIMING=1 measures the second pass at 1280x736. Select one layout, compare and flag
 * combination without SSBO writes (their shader uses a fixed 64-pixel stride).
 * ZS_REPEAT_PASS=1 adds a second identical LOAD pass without rebinding (flags 1 or 4224).
 * Mode 2 first uses read-only depth, then read-only stencil (flags 4224). Timing covers both.
 * ZS_RECORD_DRAWS=N times only recording N draws in the test pass, without submission.
 * The host predicts color, depth, stencil, occlusion, and per-pixel atomic results. Run with
 * PANVK_G2_ZS_EXP=0 and 1. Mode 2 is an unsafe negative control and should fail.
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
#include "zs_spv.h"

#ifndef ZS_DERIV
#define ZS_DERIV 0
#endif

static unsigned W = 64, H = 48;
#define PIXELS (W * H)
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s:%d: %s: %d\n", __FILE__, __LINE__, #call, r_); exit(1); } } while (0)
#define DEVICE_FUNCS(F) \
   F(vkGetDeviceQueue) F(vkCreateImage) F(vkGetImageMemoryRequirements) F(vkAllocateMemory) \
   F(vkBindImageMemory) F(vkCreateImageView) F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) \
   F(vkBindBufferMemory) F(vkMapMemory) F(vkCreateRenderPass) F(vkCreateFramebuffer) \
   F(vkCreateShaderModule) F(vkCreatePipelineLayout) F(vkCreateGraphicsPipelines) \
   F(vkDestroyPipeline) F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkResetCommandBuffer) \
   F(vkBeginCommandBuffer) F(vkEndCommandBuffer) F(vkCmdPipelineBarrier) F(vkCmdBeginRenderPass) \
   F(vkCmdEndRenderPass) F(vkCmdBindPipeline) F(vkCmdPushConstants) F(vkCmdDraw) \
   F(vkCmdCopyImageToBuffer) F(vkCreateFence) F(vkResetFences) F(vkQueueSubmit) F(vkWaitForFences) \
   F(vkCreateQueryPool) F(vkCmdResetQueryPool) F(vkCmdBeginQuery) F(vkCmdEndQuery) F(vkGetQueryPoolResults) \
   F(vkCmdWriteTimestamp)
/* The SSBO is also present in the layout used by shaders without side effects. */
#define DESCRIPTOR_FUNCS(F) \
   F(vkCreateDescriptorSetLayout) F(vkCreateDescriptorPool) F(vkAllocateDescriptorSets) \
   F(vkUpdateDescriptorSets) F(vkCmdBindDescriptorSets)
#define F(n) static PFN_##n n;
DEVICE_FUNCS(F)
DESCRIPTOR_FUNCS(F)
#undef F

static VkDevice device;
static VkPhysicalDeviceMemoryProperties mp;
static VkPipelineLayout layout;
static VkRenderPass passes[2];
static VkShaderModule shaders[10];

#define CLAMP_FLAGS (512u | 1024u | 2048u)

struct params { uint32_t seed, discard_enabled; };

static uint32_t
memory_type(uint32_t bits, VkMemoryPropertyFlags flags)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits & (1u << i)) && (mp.memoryTypes[i].propertyFlags & flags) == flags)
         return i;
   fprintf(stderr, "No suitable memory type\n");
   exit(1);
}

static int
compare(VkCompareOp op, float value, float stored)
{
   switch (op) {
   case VK_COMPARE_OP_NEVER: return 0;
   case VK_COMPARE_OP_LESS: return value < stored;
   case VK_COMPARE_OP_EQUAL: return value == stored;
   case VK_COMPARE_OP_LESS_OR_EQUAL: return value <= stored;
   case VK_COMPARE_OP_GREATER: return value > stored;
   case VK_COMPARE_OP_NOT_EQUAL: return value != stored;
   case VK_COMPARE_OP_GREATER_OR_EQUAL: return value >= stored;
   case VK_COMPARE_OP_ALWAYS: return 1;
   default: abort();
   }
}

static VkPipeline
pipeline(unsigned shader, VkCompareOp op, unsigned flags)
{
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = shaders[0], .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = shaders[shader], .pName = "main"}};
   VkPipelineVertexInputStateCreateInfo vertex = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkViewport viewport = {0, 0, W, H, 0, 1};
   if (flags & CLAMP_FLAGS) {
      viewport.minDepth = flags & 1024 ? 0.0f : flags & 2048 ? 0.5f : 0.25f;
      viewport.maxDepth = flags & 1024 ? 0.5f : flags & 2048 ? 1.0f : 0.75f;
   }
   VkRect2D scissor = {{0, 0}, {W, H}};
   VkPipelineViewportStateCreateInfo vp = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
   VkPipelineRasterizationStateCreateInfo raster = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
      .depthClampEnable = (flags & CLAMP_FLAGS) != 0,
      .depthBiasEnable = (flags & 16) != 0, .lineWidth = 1};
   VkPipelineMultisampleStateCreateInfo ms = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT, .alphaToCoverageEnable = VK_FALSE};
   VkStencilOpState stencil = {.failOp = flags & 8 ? VK_STENCIL_OP_INCREMENT_AND_CLAMP : VK_STENCIL_OP_KEEP,
      .passOp = flags & 64 ? VK_STENCIL_OP_INCREMENT_AND_CLAMP : VK_STENCIL_OP_KEEP,
      .depthFailOp = flags & 4 ? VK_STENCIL_OP_INCREMENT_AND_CLAMP : VK_STENCIL_OP_KEEP,
      .compareOp = flags & 4096 ? VK_COMPARE_OP_EQUAL :
                   flags & 8 ? VK_COMPARE_OP_NEVER : VK_COMPARE_OP_ALWAYS,
      .compareMask = 255, .writeMask = 255, .reference = flags & 4096 ? 0x20 : 0};
   VkPipelineDepthStencilStateCreateInfo depth = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = !(flags & 128), .depthWriteEnable = !(flags & 1), .depthCompareOp = op,
      .stencilTestEnable = (flags & (76 | 4096)) != 0, .front = stencil, .back = stencil};
   VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = VK_COLOR_COMPONENT_R_BIT};
   VkPipelineColorBlendStateCreateInfo blend = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ba};
   VkGraphicsPipelineCreateInfo info = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex,
      .pInputAssemblyState = &assembly, .pViewportState = &vp, .pRasterizationState = &raster,
      .pMultisampleState = &ms, .pDepthStencilState = &depth, .pColorBlendState = &blend,
      .layout = layout, .renderPass = passes[0]};
   VkPipeline result;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, NULL, &result));
   return result;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 2 || argc > 6) return 2;
   const int only_layout = argc > 2 ? atoi(argv[2]) : -1;
   const int only_compare = argc > 3 ? atoi(argv[3]) : -1;
   const int only_flags = argc > 4 ? atoi(argv[4]) : -1;
   const int iterations = argc > 5 ? atoi(argv[5]) : 2;
   const unsigned flags_list[] = {0, 1, 2, 4, 8, 16, 32, 64, 128, 192, 194, 6, 10, 66,
      256, 258, 260, 264, 288, 320, 512, 1024, 2048, 514, 1026, 2050, 768, 1280, 2304};
   if (only_layout < -1 || only_layout > 3 || only_compare < -1 || only_compare > 7 ||
       only_flags < -1 || only_flags > 8191 || iterations < 1 || iterations > 100 ||
       (only_flags >= 0 && (only_flags & 4096) && (only_flags & 76))) return 2;
   const int timing = getenv("ZS_TIMING") && !strcmp(getenv("ZS_TIMING"), "1");
   const char *repeat = getenv("ZS_REPEAT_PASS");
   const char *record = getenv("ZS_RECORD_DRAWS");
   int repeat_pass = 0;
   long draws = 0;
   if (repeat) {
      if (!strcmp(repeat, "1") && (only_flags == 1 || only_flags == 4224)) repeat_pass = 1;
      else if (!strcmp(repeat, "2") && only_flags == 4224) repeat_pass = 2;
      else return 2;
   }
   if (record) {
      char *end;
      draws = strtol(record, &end, 10);
      if (*end || draws < 1 || draws > 65536 || timing || repeat_pass ||
          only_layout < 0 || only_compare < 0 || only_flags < 0 || (only_flags & 32)) return 2;
   }
   if (timing) {
      if (only_layout < 0 || only_compare < 0 || only_flags < 0 || (only_flags & 256)) return 2;
      W = 1280;
      H = 736;
   }

   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(library, "vk_icdGetInstanceProcAddr");
   if (!get) get = dlsym(library, "vkGetInstanceProcAddr");
   PFN_vkCreateInstance create = NULL;
   if (!get) {
      hwvulkan_device_t *hal = NULL;
      hwvulkan_module_t *module = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      if (!module || module->common.methods->open(&module->common, HWVULKAN_DEVICE_0,
                                                 (hw_device_t **)&hal)) return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create) create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "g2_zs", .apiVersion = ZS_DERIV ? VK_API_VERSION_1_3 : VK_API_VERSION_1_1};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   CHECK(create(&ici, NULL, &instance));
#define LOAD(n) PFN_##n n = (PFN_##n)get(instance, #n); if (!n) return 1
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkGetPhysicalDeviceProperties);
   LOAD(vkGetPhysicalDeviceMemoryProperties);
   LOAD(vkGetPhysicalDeviceFeatures);
#if ZS_DERIV
   LOAD(vkGetPhysicalDeviceFeatures2);
#endif
   LOAD(vkGetPhysicalDeviceQueueFamilyProperties);
   LOAD(vkGetPhysicalDeviceFormatProperties);
   LOAD(vkCreateDevice);
   LOAD(vkGetDeviceProcAddr);
#undef LOAD
   uint32_t count = 1;
   VkPhysicalDevice physical;
   VkResult enumeration = vkEnumeratePhysicalDevices(instance, &count, &physical);
   if ((enumeration != VK_SUCCESS && enumeration != VK_INCOMPLETE) || !count) return 1;
   VkPhysicalDeviceProperties props;
   vkGetPhysicalDeviceProperties(physical, &props);
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceFeatures supported, enabled = {0};
   vkGetPhysicalDeviceFeatures(physical, &supported);
   enabled.occlusionQueryPrecise = supported.occlusionQueryPrecise;
   enabled.fragmentStoresAndAtomics = supported.fragmentStoresAndAtomics;
   enabled.depthClamp = supported.depthClamp;
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_D32_SFLOAT_S8_UINT, &fp);
   if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) ||
       !(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_TRANSFER_SRC_BIT)) {
      fprintf(stderr, "D32_SFLOAT_S8_UINT attachment/readback unsupported\n");
      return 1;
   }
   uint32_t queue_count = 0;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, NULL);
   VkQueueFamilyProperties *families = calloc(queue_count, sizeof(*families));
   if (!families) return 1;
   vkGetPhysicalDeviceQueueFamilyProperties(physical, &queue_count, families);
   uint32_t family = 0;
   while (family < queue_count && !(families[family].queueFlags & VK_QUEUE_GRAPHICS_BIT)) family++;
   const uint32_t bits = family < queue_count ? families[family].timestampValidBits : 0;
   free(families);
   if (family == queue_count) return 1;
   if (timing && !bits) {
      fprintf(stderr, "Graphics timestamps unsupported\n");
      return 1;
   }
   float priority = 1;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi, .pEnabledFeatures = &enabled};
#if ZS_DERIV
   VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES};
   VkPhysicalDeviceFeatures2 features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &demote};
   vkGetPhysicalDeviceFeatures2(physical, &features);
   if (props.apiVersion < VK_API_VERSION_1_3 || !demote.shaderDemoteToHelperInvocation) {
      fprintf(stderr, "ZS_ERROR requires Vulkan 1.3 and shaderDemoteToHelperInvocation\n");
      return 1;
   }
   di.pNext = &demote;
#endif
   CHECK(vkCreateDevice(physical, &di, NULL, &device));
   printf("ZS_FEATURES precise=%u demote=%d deriv=%d samples=1 a2c=0\n",
          enabled.occlusionQueryPrecise, ZS_DERIV, ZS_DERIV);
   fflush(stdout);
#define F(n) n = (PFN_##n)vkGetDeviceProcAddr(device, #n); if (!n) return 1;
   DEVICE_FUNCS(F)
   DESCRIPTOR_FUNCS(F)
#undef F
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);

   VkImage images[2];
   VkImageView views[2];
   const VkImageAspectFlags aspects[2] = {VK_IMAGE_ASPECT_COLOR_BIT,
      VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT};
   const VkFormat formats[2] = {VK_FORMAT_R32_UINT, VK_FORMAT_D32_SFLOAT_S8_UINT};
   for (unsigned i = 0; i < 2; i++) {
      VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D, .format = formats[i], .extent = {W, H, 1},
         .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
            (i ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT)};
      CHECK(vkCreateImage(device, &ii, NULL, &images[i]));
      VkMemoryRequirements req;
      vkGetImageMemoryRequirements(device, images[i], &req);
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = req.size,
         .memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      VkDeviceMemory mem;
      CHECK(vkAllocateMemory(device, &ai, NULL, &mem));
      CHECK(vkBindImageMemory(device, images[i], mem, 0));
      VkImageViewCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = images[i], .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = formats[i],
         .subresourceRange = {aspects[i], 0, 1, 0, 1}};
      CHECK(vkCreateImageView(device, &vi, NULL, &views[i]));
   }
   const VkDeviceSize alignment = props.limits.minStorageBufferOffsetAlignment;
   const VkDeviceSize hit_offset = ((PIXELS * 9 + alignment - 1) / alignment) * alignment;
   VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = hit_offset + PIXELS * sizeof(uint32_t),
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
   VkBuffer buffer;
   CHECK(vkCreateBuffer(device, &bi, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, buffer, &req);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size,
      .memoryTypeIndex = memory_type(req.memoryTypeBits,
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
   VkDeviceMemory memory;
   CHECK(vkAllocateMemory(device, &ai, NULL, &memory));
   CHECK(vkBindBufferMemory(device, buffer, memory, 0));
   uint8_t *mapped;
   CHECK(vkMapMemory(device, memory, 0, VK_WHOLE_SIZE, 0, (void **)&mapped));

   VkAttachmentDescription attachments[2] = {0};
   for (unsigned i = 0; i < 2; i++)
      attachments[i] = (VkAttachmentDescription){.format = formats[i], .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE,
         .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_GENERAL};
   VkAttachmentReference depth_ref = {1, VK_IMAGE_LAYOUT_GENERAL};
   VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &color_ref, .pDepthStencilAttachment = &depth_ref};
   VkRenderPassCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 2, .pAttachments = attachments, .subpassCount = 1, .pSubpasses = &subpass};
   CHECK(vkCreateRenderPass(device, &ri, NULL, &passes[0]));
   for (unsigned i = 0; i < 2; i++) {
      attachments[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      attachments[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
   }
   CHECK(vkCreateRenderPass(device, &ri, NULL, &passes[1]));
   VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = passes[0], .attachmentCount = 2, .pAttachments = views,
      .width = W, .height = H, .layers = 1};
   VkFramebuffer framebuffer;
   CHECK(vkCreateFramebuffer(device, &fi, NULL, &framebuffer));
   VkPushConstantRange push = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(struct params)};
   VkDescriptorSetLayoutBinding binding = {.binding = 0, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT};
   VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding};
   VkDescriptorSetLayout descriptor_layout;
   CHECK(vkCreateDescriptorSetLayout(device, &dli, NULL, &descriptor_layout));
   VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
   VkDescriptorPool descriptor_pool;
   CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &descriptor_pool));
   VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = descriptor_pool, .descriptorSetCount = 1, .pSetLayouts = &descriptor_layout};
   VkDescriptorSet descriptor;
   CHECK(vkAllocateDescriptorSets(device, &dai, &descriptor));
   VkDescriptorBufferInfo dbi = {.buffer = buffer, .offset = hit_offset, .range = PIXELS * sizeof(uint32_t)};
   VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
      .dstSet = descriptor, .dstBinding = 0, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
   vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
   VkPipelineLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &descriptor_layout,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &push};
   CHECK(vkCreatePipelineLayout(device, &li, NULL, &layout));
   const uint32_t *codes[] = {zs_vert_spv, zs_prepare_spv,
      zs_frag0_spv, zs_frag1_spv, zs_frag2_spv, zs_frag3_spv,
      zs_sidefx0_spv, zs_sidefx1_spv, zs_sidefx2_spv, zs_sidefx3_spv};
   const size_t sizes[] = {sizeof(zs_vert_spv), sizeof(zs_prepare_spv),
      sizeof(zs_frag0_spv), sizeof(zs_frag1_spv), sizeof(zs_frag2_spv), sizeof(zs_frag3_spv),
      sizeof(zs_sidefx0_spv), sizeof(zs_sidefx1_spv), sizeof(zs_sidefx2_spv), sizeof(zs_sidefx3_spv)};
   for (unsigned i = 0; i < sizeof(shaders) / sizeof(shaders[0]); i++) {
      VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = sizes[i], .pCode = codes[i]};
      CHECK(vkCreateShaderModule(device, &smi, NULL, &shaders[i]));
   }
   VkPipeline prepare = pipeline(1, VK_COMPARE_OP_ALWAYS, 0);
   VkCommandPoolCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = family};
   VkCommandPool command_pool;
   CHECK(vkCreateCommandPool(device, &ci, NULL, &command_pool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cai, &cmd));
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fci, NULL, &fence));
   VkQueryPoolCreateInfo qci = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = 1};
   VkQueryPool query_pool;
   CHECK(vkCreateQueryPool(device, &qci, NULL, &query_pool));
   VkQueryPool timestamps = VK_NULL_HANDLE;
   if (timing) {
      qci.queryType = VK_QUERY_TYPE_TIMESTAMP;
      qci.queryCount = 2;
      CHECK(vkCreateQueryPool(device, &qci, NULL, &timestamps));
   }
   unsigned cases = 0, failed = 0, skipped = 0;
   uint64_t mismatches = 0;
   for (int depth_layout = 0; depth_layout < 4; depth_layout++) {
      if (only_layout != -1 && only_layout != depth_layout) continue;
      for (int cmp = 0; cmp < 8; cmp++) {
         if (only_compare != -1 && only_compare != cmp) continue;
         const unsigned flag_count = only_flags < 0 ? sizeof(flags_list) / sizeof(flags_list[0]) : 1;
         for (unsigned fc = 0; fc < flag_count; fc++) {
            const unsigned flags = only_flags < 0 ? flags_list[fc] : (unsigned)only_flags;
            if (((flags & 256) && !enabled.fragmentStoresAndAtomics) ||
                ((flags & CLAMP_FLAGS) && !enabled.depthClamp)) {
               printf("ZS_SKIP layout=%d compare=%d flags=%u feature=%s\n", depth_layout, cmp, flags,
                  (flags & 256) && !enabled.fragmentStoresAndAtomics ? "fragmentStoresAndAtomics" : "depthClamp");
               skipped += iterations;
               continue;
            }
            VkPipeline test = pipeline(2 + depth_layout + ((flags & 256) ? 4 : 0), cmp, flags);
            VkPipeline first = repeat_pass == 2 ? pipeline(2 + depth_layout, cmp, 1) : test;
            for (int iter = 0; iter < iterations; iter++) {
               struct params p = {(uint32_t)iter, ((flags & 2) != 0) | ((flags & CLAMP_FLAGS) ? 2u : 0u)};
               memset(mapped + hit_offset, 0, PIXELS * sizeof(uint32_t));
               CHECK(vkResetCommandBuffer(cmd, 0));
               VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
               CHECK(vkBeginCommandBuffer(cmd, &begin));
               vkCmdResetQueryPool(cmd, query_pool, 0, 1);
               if (timing) vkCmdResetQueryPool(cmd, timestamps, 0, 2);
               VkImageMemoryBarrier images_to_att[2];
               for (unsigned i = 0; i < 2; i++)
                  images_to_att[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                     .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                     .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                     .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                     .image = images[i], .subresourceRange = {aspects[i], 0, 1, 0, 1}};
               vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    0, 0, NULL, 0, NULL, 2, images_to_att);
               VkClearValue clear[2] = {{.color = {.uint32 = {0}}}, {.depthStencil = {1, 0x20}}};
               VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
                  .renderPass = passes[0], .framebuffer = framebuffer, .renderArea = {{0, 0}, {W, H}},
                  .clearValueCount = 2, .pClearValues = clear};
               vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, prepare);
               vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(p), &p);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               VkMemoryBarrier barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                  .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                  .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
               vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                    0, 1, &barrier, 0, NULL, 0, NULL);
               rbi.renderPass = passes[1];
               if (timing) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 0);
               vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, first);
               vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &descriptor, 0, NULL);
               if (draws) {
                  struct timespec start, stop;
                  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &start)) return 1;
                  for (long j = 0; j < draws; j++) vkCmdDraw(cmd, 3, 1, 0, 0);
                  if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &stop)) return 1;
                  vkCmdEndRenderPass(cmd);
                  CHECK(vkEndCommandBuffer(cmd));
                  long long ns = (stop.tv_sec - start.tv_sec) * 1000000000LL + stop.tv_nsec - start.tv_nsec;
                  printf("ZS_RECORD iter=%d draws=%ld thread_ns=%lld\n", iter, draws, ns);
                  continue;
               }
               if (repeat_pass) {
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                       0, 1, &barrier, 0, NULL, 0, NULL);
                  vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
                  if (first != test) vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, test);
               }
               if (flags & 32)
                  vkCmdBeginQuery(cmd, query_pool, 0, enabled.occlusionQueryPrecise ? VK_QUERY_CONTROL_PRECISE_BIT : 0);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               if (flags & 32) vkCmdEndQuery(cmd, query_pool, 0);
               vkCmdEndRenderPass(cmd);
               if (timing) vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, timestamps, 1);
               barrier.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
               vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                    0, 1, &barrier, 0, NULL, 0, NULL);
               for (unsigned i = 0; i < 3; i++) {
                  VkBufferImageCopy copy = {.bufferOffset = (VkDeviceSize)PIXELS * 4 * i,
                     .imageSubresource = {i == 0 ? VK_IMAGE_ASPECT_COLOR_BIT :
                        i == 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_STENCIL_BIT, 0, 0, 1},
                     .imageExtent = {W, H, 1}};
                  vkCmdCopyImageToBuffer(cmd, images[i != 0], VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &copy);
               }
               barrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT;
               barrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
               vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                    VK_PIPELINE_STAGE_HOST_BIT,
                                    0, 1, &barrier, 0, NULL, 0, NULL);
               CHECK(vkEndCommandBuffer(cmd));
               CHECK(vkResetFences(device, 1, &fence));
               VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
                  .commandBufferCount = 1, .pCommandBuffers = &cmd};
               CHECK(vkQueueSubmit(queue, 1, &si, fence));
               CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(30000000000)));
               if (timing) {
                  uint64_t ticks[2];
                  CHECK(vkGetQueryPoolResults(device, timestamps, 0, 2, sizeof(ticks), ticks,
                     sizeof(ticks[0]), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
                  uint64_t delta = (ticks[1] - ticks[0]) & (UINT64_MAX >> (64 - bits));
                  printf("ZS_TIME iter=%d gpu_us=%.3f\n", iter, delta * (double)props.limits.timestampPeriod / 1000);
               }
               uint64_t bad = 0, passed = 0;
               for (unsigned y = 0; y < H; y++) {
                  for (unsigned x = 0; x < W; x++) {
                     const unsigned i = y * W + x;
                     const float stored = (1 + (y + p.seed) % 3) * 0.25f;
                     const float delta = ((x + p.seed) & 1) * ((flags & CLAMP_FLAGS) ? 0.5f : 0.25f);
                     float z = flags & 1024 ? 0.25f : flags & 2048 ? 0.75f : 0.5f;
                     if (depth_layout == 2) z += delta;
                     else if (depth_layout == 3) z -= delta;
                     else if (depth_layout == 0) z += ((x + p.seed) & 2) ? -delta : delta;
                     if (flags & CLAMP_FLAGS) {
                        const float lo = flags & 1024 ? 0.0f : flags & 2048 ? 0.5f : 0.25f;
                        const float hi = flags & 1024 ? 0.5f : flags & 2048 ? 1.0f : 0.75f;
                        z = z < lo ? lo : z > hi ? hi : z;
                     }
                     const int discarded = (flags & 2) && ((x + y + p.seed) & 3) == 0;
                     const int zpass = (flags & 128) || compare(cmp, z, stored);
                     const int survives = !discarded && !(flags & 8) && zpass;
                     const uint32_t color = survives ? 0x12340000u | ((x + p.seed) & 255u) | ((y & 255u) << 8) : 0;
                     const float depth = survives && !(flags & 129) ? z : stored;
                     const uint8_t stencil = 0x20 + (!discarded &&
                        ((flags & 8) || ((flags & 4) && !zpass) || ((flags & 64) && zpass)));
                     const uint32_t got_color = ((const uint32_t *)mapped)[i];
                     const float got_depth = ((const float *)(mapped + PIXELS * 4))[i];
                     const uint8_t got_stencil = mapped[PIXELS * 8 + i];
                     const uint32_t got_hits = ((const uint32_t *)(mapped + hit_offset))[i];
                     const uint32_t hits = (flags & 256) != 0;
                     passed += survives;
                     if (color != got_color || depth != got_depth || stencil != got_stencil || hits != got_hits) {
                        if (!bad)
                           fprintf(stderr, "ZS_MISMATCH layout=%d compare=%d flags=%u iter=%d x=%u y=%u "
                              "color=%08x/%08x depth=%f/%f stencil=%u/%u hits=%u/%u\n", depth_layout, cmp, flags,
                              iter, x, y, got_color, color, got_depth, depth, got_stencil, stencil, got_hits, hits);
                        bad++;
                     }
                  }
               }
               if (flags & 32) {
                  uint64_t got;
                  CHECK(vkGetQueryPoolResults(device, query_pool, 0, 1, sizeof(got), &got, sizeof(got),
                                             VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
                  if (enabled.occlusionQueryPrecise ? got != passed : !!got != !!passed) {
                     fprintf(stderr, "ZS_QUERY layout=%d compare=%d flags=%u got=%llu expected=%llu precise=%u\n",
                        depth_layout, cmp, flags, (unsigned long long)got, (unsigned long long)passed,
                        enabled.occlusionQueryPrecise);
                     bad++;
                  }
               }
               cases++;
               failed += bad != 0;
               mismatches += bad;
            }
            if (first != test) vkDestroyPipeline(device, first, NULL);
            vkDestroyPipeline(device, test, NULL);
         }
      }
   }
   if (draws) return skipped ? 1 : 0;
   printf("ZS_RESULT dev=%s cases=%u failed=%u bad=%llu skipped=%u\n",
      props.deviceName, cases, failed, (unsigned long long)mismatches, skipped);
   return failed != 0;
}
