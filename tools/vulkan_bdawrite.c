/* Correctness test for constants a fragment shader reads through a buffer device address held in
 * a push constant (PAN_G2_BDA_PUSH hoists those reads into the vertex/tiler command stream), when
 * the buffer is written on the GPU between two draws and the barrier names only the fragment
 * stage as destination.
 *
 * usage: vulkan_bdawrite <driver.so> [frames]     (frames default 20; BDAWRITE_OUTSIDE=1 moves the
 *   read inside the branch to offset 48, past the bytes read unconditionally)
 * Per frame, in one command buffer and one submission:
 *   1. write X := A (vkCmdCopyBuffer from staging, or a compute dispatch with BDAWRITE_COMPUTE=1)
 *   2. barrier on X, dst stage FRAGMENT_SHADER only
 *   3. draw to RT1, push constants {address of X, flag = 1}: RT1 = X.v0 + X.v32 + X.v16
 *   4. write X := B, 5. the same barrier
 *   6. draw to RT2 with flag = 0: RT2 = X.v0 + X.v32
 *   7. copy both targets to a host buffer and compare every pixel exactly.
 * A and B change every frame, so a stale read from the previous frame is caught too.
 * Between a draw and the next write of X there is a write-after-read barrier from the vertex and
 * fragment stages, so only the read-after-write hazard under test is left open.
 * BDAWRITE_PILOT=1 (PAN_G2_PILOT): the last four words of X hold bit patterns and the shader
 *   also writes integer tests on them and on a push constant word to the z and w channels.
 * Prints BDAWRITE_RESULT frames=.. bad_rt1=.. bad_rt2=.. first_bad=.. got=.. want=..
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

#include "bdawrite_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

#define SIZE 64
#define X_SIZE 256

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp->memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp->memoryTypes[t].propertyFlags & want) == want)
         return t;
   return 0;
}

static float
half_to_float(uint16_t h)
{
   uint32_t sign = (uint32_t)(h & 0x8000) << 16, exp = (h >> 10) & 31, mant = h & 0x3ff, x;
   if (exp == 0) {
      if (!mant) {
         x = sign;
      } else { /* subnormal */
         exp = 127 - 15 + 1;
         while (!(mant & 0x400)) { mant <<= 1; exp--; }
         x = sign | (exp << 23) | ((mant & 0x3ff) << 13);
      }
   } else if (exp == 31) {
      x = sign | 0x7f800000 | (mant << 13);
   } else {
      x = sign | ((exp - 15 + 127) << 23) | (mant << 13);
   }
   float f;
   memcpy(&f, &x, 4);
   return f;
}

/* 16 floats of a block. Multiples of 0.25 below 512 sums, so exact even in R16G16B16A16_SFLOAT. */
static void
block_values(uint32_t frame, int second, float *v)
{
   float base = (float)((frame % 60) * 2 + 1 + (second ? 1 : 0));
   for (uint32_t i = 0; i < 16; i++)
      v[i] = base + 0.25f * (float)i;
}

static uint32_t
pilot_word(uint32_t frame, int second, uint32_t i)
{
   uint32_t x = (frame * 4 + (second ? 2 : 0) + 1) * 2654435761u + i * 0x9e3779b9u;
   x ^= x >> 15; x *= 0x2c1b3c6du; x ^= x >> 12; x *= 0x297a2d39u; x ^= x >> 15;
   /* Keep the word a normal float: the compute path moves it as one. */
   const uint32_t exp = (x >> 23) & 0xff;
   if (exp == 0) x |= 1u << 23;
   if (exp == 0xff) x &= ~(1u << 23);
   return x;
}

/* The fragment shader's tests (fixtures/bdawrite.frag, PILOT). */
static void
pilot_want(const uint32_t *w, uint32_t k, float *mask_out, float *acc_out)
{
   const int c0 = ((w[0] >> 3) & 3u) == 3u;
   const int c1 = ((w[0] >> 8) & 7u) == 5u;
   const int c2 = (w[1] & 0xffu) < 37u;
   const int c3 = ((w[1] | k) & 0x00100000u) != 0u;
   const int c4 = ((w[2] + k) & 0x10u) != 0u;
   const int c5 = ((w[2] - w[3]) >> 31) == 1u;
   const int c6 = (~w[3] & 0xf0u) == 0x30u;
   const int c7 = (((w[0] << 5) ^ w[1]) & 0x4000u) != 0u;
   const int c8 = (int32_t)(w[0] & 0xffffu) < (int32_t)(w[1] & 0xffffu);
   const int c9 = ((c0 ? w[2] : w[3]) & 1u) != 0u;
   const int c10 = (w[3] & 0xfffu) >= (k & 0xfffu);
   const int c11 = ((k >> 4) & 3u) == 2u;
   const int c12 = (c2 && !c6) || c5;
   *mask_out = (float)(c0 | c1 << 1 | c2 << 2 | c3 << 3 | c4 << 4 | c5 << 5 | c6 << 6 | c7 << 7 |
                       c8 << 8 | c9 << 9 | c10 << 10);
   *acc_out = (float)(c1 | c2 << 1 | c3 << 2 | c4 << 3 | c5 << 4 | c6 << 5 | c7 << 6 | c8 << 7 |
                      c9 << 8 | c11 << 9 | c12 << 10);
}

struct target {
   VkImage image;
   VkImageView view;
   VkFramebuffer framebuffer;
};

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 2) {
      fprintf(stderr, "usage: %s driver.so [frames]\n", argv[0]);
      return 2;
   }
   uint32_t frames = argc > 2 ? strtoul(argv[2], NULL, 10) : 20;
   if (frames < 1) frames = 1;
   int use_compute = getenv("BDAWRITE_COMPUTE") && getenv("BDAWRITE_COMPUTE")[0] == '1';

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
      .pApplicationName = "g2_bdawrite", .apiVersion = VK_API_VERSION_1_2};
   VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application};
   VkInstance instance;
   CHECK(create(&instance_info, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkGetPhysicalDeviceMemoryProperties);
   LOAD(vkGetPhysicalDeviceFormatProperties);
   LOAD(vkGetPhysicalDeviceFeatures);
   LOAD(vkCreateDevice);
   LOAD(vkGetDeviceProcAddr);
   PFN_vkGetDeviceProcAddr get_dev = vkGetDeviceProcAddr;
   uint32_t n = 1;
   VkPhysicalDevice physical;
   VkResult enumerated = vkEnumeratePhysicalDevices(instance, &n, &physical);
   if (enumerated != VK_SUCCESS && enumerated != VK_INCOMPLETE) {
      fprintf(stderr, "vkEnumeratePhysicalDevices failed: %d\n", enumerated);
      return 1;
   }
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceFeatures features;
   vkGetPhysicalDeviceFeatures(physical, &features);
   features.robustBufferAccess = VK_FALSE;

   /* R32G32B32A32_SFLOAT when it is a usable colour attachment, else R16G16B16A16_SFLOAT. */
   VkFormatProperties fp;
   vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R32G32B32A32_SFLOAT, &fp);
   VkFormat format = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT) ?
      VK_FORMAT_R32G32B32A32_SFLOAT : VK_FORMAT_R16G16B16A16_SFLOAT;
   uint32_t texel = format == VK_FORMAT_R32G32B32A32_SFLOAT ? 16 : 8;

   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkPhysicalDeviceBufferDeviceAddressFeatures bda_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
      .bufferDeviceAddress = VK_TRUE};
   VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &bda_features, .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
      .pEnabledFeatures = &features};
   VkDevice device;
   CHECK(vkCreateDevice(physical, &device_info, NULL, &device));

   DLOAD(vkGetDeviceQueue); DLOAD(vkCreateBuffer); DLOAD(vkGetBufferMemoryRequirements);
   DLOAD(vkAllocateMemory); DLOAD(vkBindBufferMemory); DLOAD(vkMapMemory);
   DLOAD(vkGetBufferDeviceAddress);
   DLOAD(vkCreateImage); DLOAD(vkGetImageMemoryRequirements); DLOAD(vkBindImageMemory);
   DLOAD(vkCreateImageView); DLOAD(vkCreateRenderPass); DLOAD(vkCreateFramebuffer);
   DLOAD(vkCreateShaderModule); DLOAD(vkCreatePipelineLayout);
   DLOAD(vkCreateGraphicsPipelines); DLOAD(vkCreateComputePipelines);
   DLOAD(vkCreateDescriptorSetLayout); DLOAD(vkCreateDescriptorPool);
   DLOAD(vkAllocateDescriptorSets); DLOAD(vkUpdateDescriptorSets);
   DLOAD(vkCreateCommandPool); DLOAD(vkAllocateCommandBuffers);
   DLOAD(vkBeginCommandBuffer); DLOAD(vkEndCommandBuffer); DLOAD(vkResetCommandBuffer);
   DLOAD(vkCmdCopyBuffer); DLOAD(vkCmdPipelineBarrier); DLOAD(vkCmdBeginRenderPass);
   DLOAD(vkCmdEndRenderPass); DLOAD(vkCmdBindPipeline); DLOAD(vkCmdPushConstants);
   DLOAD(vkCmdDraw); DLOAD(vkCmdCopyImageToBuffer); DLOAD(vkCmdBindDescriptorSets);
   DLOAD(vkCmdDispatch);
   DLOAD(vkCreateFence); DLOAD(vkResetFences); DLOAD(vkWaitForFences); DLOAD(vkQueueSubmit);

   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);

   /* Buffers: 0 = X, 1 = staging S (A at 0, B at 64), 2 = readback R. */
   const VkDeviceSize readback_size = 2ull * SIZE * SIZE * texel;
   const VkDeviceSize sizes[3] = {X_SIZE, 128, readback_size};
   const VkBufferUsageFlags usages[3] = {
      VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
         VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
      VK_BUFFER_USAGE_TRANSFER_SRC_BIT, VK_BUFFER_USAGE_TRANSFER_DST_BIT};
   VkBuffer buffers[3];
   VkDeviceMemory memories[3];
   void *mapped[3] = {NULL, NULL, NULL};
   for (unsigned i = 0; i < 3; i++) {
      VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = sizes[i], .usage = usages[i]};
      CHECK(vkCreateBuffer(device, &bci, NULL, &buffers[i]));
      VkMemoryRequirements mr;
      vkGetBufferMemoryRequirements(device, buffers[i], &mr);
      VkMemoryAllocateFlagsInfo afi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
         .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .pNext = i == 0 ? &afi : NULL, .allocationSize = mr.size,
         .memoryTypeIndex = memory_type(&mp, mr.memoryTypeBits, i == 0 ?
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT :
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      CHECK(vkAllocateMemory(device, &ai, NULL, &memories[i]));
      CHECK(vkBindBufferMemory(device, buffers[i], memories[i], 0));
      if (i != 0)
         CHECK(vkMapMemory(device, memories[i], 0, sizes[i], 0, &mapped[i]));
   }
   VkBufferDeviceAddressInfo bai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
      .buffer = buffers[0]};
   const uint64_t x_address = vkGetBufferDeviceAddress(device, &bai);

   /* Render pass and the two targets. */
   VkAttachmentDescription attachment = {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL};
   VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   VkSubpassDescription subpass = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = 1, .pColorAttachments = &color_ref};
   VkSubpassDependency dependency = {.srcSubpass = 0, .dstSubpass = VK_SUBPASS_EXTERNAL,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_TRANSFER_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &attachment, .subpassCount = 1, .pSubpasses = &subpass,
      .dependencyCount = 1, .pDependencies = &dependency};
   VkRenderPass render_pass;
   CHECK(vkCreateRenderPass(device, &rpi, NULL, &render_pass));

   struct target targets[2];
   for (unsigned i = 0; i < 2; i++) {
      VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
         .imageType = VK_IMAGE_TYPE_2D, .format = format, .extent = {SIZE, SIZE, 1},
         .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT,
         .tiling = VK_IMAGE_TILING_OPTIMAL,
         .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
      CHECK(vkCreateImage(device, &ici, NULL, &targets[i].image));
      VkMemoryRequirements mr;
      vkGetImageMemoryRequirements(device, targets[i].image, &mr);
      VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = mr.size, .memoryTypeIndex =
            memory_type(&mp, mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
      VkDeviceMemory memory;
      CHECK(vkAllocateMemory(device, &ai, NULL, &memory));
      CHECK(vkBindImageMemory(device, targets[i].image, memory, 0));
      VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
         .image = targets[i].image, .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      CHECK(vkCreateImageView(device, &vci, NULL, &targets[i].view));
      VkFramebufferCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
         .renderPass = render_pass, .attachmentCount = 1, .pAttachments = &targets[i].view,
         .width = SIZE, .height = SIZE, .layers = 1};
      CHECK(vkCreateFramebuffer(device, &fci, NULL, &targets[i].framebuffer));
   }

   /* Graphics pipeline: pc = {uint64 base; uint flag} for the fragment stage. */
   VkShaderModule vs, fs, cs = VK_NULL_HANDLE;
   VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof(bdawrite_vert_spv), .pCode = bdawrite_vert_spv};
   CHECK(vkCreateShaderModule(device, &smi, NULL, &vs));
   /* BDAWRITE_OUTSIDE=1: the read inside the branch is at offset 48, outside the bytes the shader
    * reads unconditionally. */
   const int outside = getenv("BDAWRITE_OUTSIDE") && getenv("BDAWRITE_OUTSIDE")[0] == '1';
   const int pilot = getenv("BDAWRITE_PILOT") && getenv("BDAWRITE_PILOT")[0] == '1';
   smi.codeSize = outside ? sizeof(bdawrite_frag_outside_spv) : sizeof(bdawrite_frag_spv);
   smi.pCode = outside ? bdawrite_frag_outside_spv : bdawrite_frag_spv;
   if (pilot) {
      if (outside) { fprintf(stderr, "BDAWRITE_PILOT excludes BDAWRITE_OUTSIDE\n"); return 1; }
      smi.codeSize = sizeof(bdawrite_frag_pilot_spv);
      smi.pCode = bdawrite_frag_pilot_spv;
   }
   CHECK(vkCreateShaderModule(device, &smi, NULL, &fs));
   smi.codeSize = sizeof(bdawrite_comp_spv);
   smi.pCode = bdawrite_comp_spv;
   CHECK(vkCreateShaderModule(device, &smi, NULL, &cs));

   struct { uint64_t base; uint32_t flag; uint32_t key; } pc;
   VkPushConstantRange graphics_range = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc)};
   VkPipelineLayoutCreateInfo gli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &graphics_range};
   VkPipelineLayout graphics_layout;
   CHECK(vkCreatePipelineLayout(device, &gli, NULL, &graphics_layout));

   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
   VkPipelineVertexInputStateCreateInfo vertex_input = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   VkPipelineInputAssemblyStateCreateInfo assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkViewport viewport = {0, 0, SIZE, SIZE, 0, 1};
   VkRect2D scissor = {{0, 0}, {SIZE, SIZE}};
   VkPipelineViewportStateCreateInfo viewport_state = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &scissor};
   VkPipelineRasterizationStateCreateInfo raster = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo multisample = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState blend_attachment = {.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo blend = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &blend_attachment};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex_input,
      .pInputAssemblyState = &assembly, .pViewportState = &viewport_state,
      .pRasterizationState = &raster, .pMultisampleState = &multisample,
      .pColorBlendState = &blend, .layout = graphics_layout, .renderPass = render_pass};
   VkPipeline graphics_pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &graphics_pipeline));

   /* Compute path: X as a storage buffer, 16 floats of push constants. */
   VkPipelineLayout compute_layout = VK_NULL_HANDLE;
   VkPipeline compute_pipeline = VK_NULL_HANDLE;
   VkDescriptorSet set = VK_NULL_HANDLE;
   if (use_compute) {
      VkDescriptorSetLayoutBinding binding = {.binding = 0,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
         .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
      VkDescriptorSetLayoutCreateInfo sli = {
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = 1, .pBindings = &binding};
      VkDescriptorSetLayout set_layout;
      CHECK(vkCreateDescriptorSetLayout(device, &sli, NULL, &set_layout));
      VkPushConstantRange compute_range = {VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
      VkPipelineLayoutCreateInfo cli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
         .setLayoutCount = 1, .pSetLayouts = &set_layout,
         .pushConstantRangeCount = 1, .pPushConstantRanges = &compute_range};
      CHECK(vkCreatePipelineLayout(device, &cli, NULL, &compute_layout));
      VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"},
         .layout = compute_layout};
      CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, NULL, &compute_pipeline));
      VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
      VkDescriptorPool pool;
      CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
      VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
      CHECK(vkAllocateDescriptorSets(device, &dai, &set));
      VkDescriptorBufferInfo dbi = {buffers[0], 0, VK_WHOLE_SIZE};
      VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
         .dstSet = set, .dstBinding = 0, .descriptorCount = 1,
         .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .pBufferInfo = &dbi};
      vkUpdateDescriptorSets(device, 1, &write, 0, NULL);
   }

   VkCommandPoolCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = 0};
   VkCommandPool command_pool;
   CHECK(vkCreateCommandPool(device, &cpci, NULL, &command_pool));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fci, NULL, &fence));

   /* The barrier under test: transfer/compute write -> fragment shader uniform read only. */
   const VkPipelineStageFlags write_stage =
      use_compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_TRANSFER_BIT;
   VkBufferMemoryBarrier raw_barrier = {.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = use_compute ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .buffer = buffers[0], .offset = 0, .size = VK_WHOLE_SIZE};
   /* Write-after-read between a draw and the next write of X (execution dependency only). */
   VkMemoryBarrier war_barrier = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER};
   const VkPipelineStageFlags draw_stages = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT |
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;

   uint32_t bad[2] = {0, 0};
   int first_bad = -1;
   float got_first[4] = {0}, want_first[4] = {0};

   printf("bdawrite: path=%s format=%u frames=%u\n", use_compute ? "compute" : "copy",
          (unsigned)format, frames);

   for (uint32_t frame = 0; frame < frames; frame++) {
      float a[16], b[16];
      block_values(frame, 0, a);
      block_values(frame, 1, b);
      uint32_t words[2][4], keys[2];
      for (unsigned i = 0; i < 2; i++) {
         for (unsigned j = 0; j < 4; j++)
            words[i][j] = pilot_word(frame, i, j);
         keys[i] = pilot_word(frame, i, 7);
      }
      if (pilot) {
         memcpy(a + 12, words[0], 16);
         memcpy(b + 12, words[1], 16);
      }
      memcpy((char *)mapped[1], a, 64);
      memcpy((char *)mapped[1] + 64, b, 64);

      VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
         .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
      CHECK(vkResetCommandBuffer(cmd, 0));
      CHECK(vkBeginCommandBuffer(cmd, &begin));

      VkClearValue clear = {.color = {.float32 = {-1.0f, -1.0f, -1.0f, -1.0f}}};
      for (unsigned step = 0; step < 2; step++) {
         const float *values = step ? b : a;
         if (step) {
            /* Previous draw has read X: hold the next write until it is done. */
            vkCmdPipelineBarrier(cmd, draw_stages, write_stage, 0, 1, &war_barrier, 0, NULL,
                                 0, NULL);
         }
         if (use_compute) {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute_pipeline);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, compute_layout, 0, 1,
                                    &set, 0, NULL);
            vkCmdPushConstants(cmd, compute_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, 64, values);
            vkCmdDispatch(cmd, 1, 1, 1);
         } else {
            VkBufferCopy region = {.srcOffset = step ? 64 : 0, .dstOffset = 0, .size = 64};
            vkCmdCopyBuffer(cmd, buffers[1], buffers[0], 1, &region);
         }
         vkCmdPipelineBarrier(cmd, write_stage, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 0, NULL,
                              1, &raw_barrier, 0, NULL);
         VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .renderPass = render_pass, .framebuffer = targets[step].framebuffer,
            .renderArea = {{0, 0}, {SIZE, SIZE}}, .clearValueCount = 1, .pClearValues = &clear};
         vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
         vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, graphics_pipeline);
         pc.base = x_address;
         pc.flag = step ? 0 : 1;
         pc.key = pilot ? keys[step] : 0;
         vkCmdPushConstants(cmd, graphics_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(pc), &pc);
         vkCmdDraw(cmd, 3, 1, 0, 0);
         vkCmdEndRenderPass(cmd);
      }
      for (unsigned i = 0; i < 2; i++) {
         VkBufferImageCopy copy = {.bufferOffset = (VkDeviceSize)i * SIZE * SIZE * texel,
            .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {SIZE, SIZE, 1}};
         vkCmdCopyImageToBuffer(cmd, targets[i].image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                buffers[2], 1, &copy);
      }
      VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
                           &host, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));

      VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
         .commandBufferCount = 1, .pCommandBuffers = &cmd};
      CHECK(vkResetFences(device, 1, &fence));
      CHECK(vkQueueSubmit(queue, 1, &submit, fence));
      CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 10ull * 1000 * 1000 * 1000));

      for (unsigned i = 0; i < 2; i++) {
         float want[4];
         for (unsigned c = 0; c < 4; c++) {
            const float *p = i ? b : a;
            want[c] = p[c] + p[8 + c] + (i ? 0.0f : p[(outside ? 12 : 4) + c]);
         }
         if (pilot)
            pilot_want(words[i], keys[i], &want[2], &want[3]);
         const char *base = (const char *)mapped[2] + (size_t)i * SIZE * SIZE * texel;
         uint32_t frame_bad = 0;
         for (uint32_t px = 0; px < SIZE * SIZE; px++) {
            float got[4];
            if (texel == 16) {
               memcpy(got, base + (size_t)px * 16, 16);
            } else {
               uint16_t h[4];
               memcpy(h, base + (size_t)px * 8, 8);
               for (unsigned c = 0; c < 4; c++) got[c] = half_to_float(h[c]);
            }
            if (got[0] != want[0] || got[1] != want[1] || got[2] != want[2] || got[3] != want[3]) {
               frame_bad++;
               if (first_bad < 0) {
                  first_bad = (int)frame;
                  memcpy(got_first, got, sizeof(got));
                  memcpy(want_first, want, sizeof(want));
               }
            }
         }
         bad[i] += frame_bad;
      }
   }

   printf("BDAWRITE_RESULT frames=%u bad_rt1=%u bad_rt2=%u first_bad=%d "
          "got=%g,%g,%g,%g want=%g,%g,%g,%g\n", frames, bad[0], bad[1], first_bad,
          got_first[0], got_first[1], got_first[2], got_first[3],
          want_first[0], want_first[1], want_first[2], want_first[3]);
   return bad[0] || bad[1] ? 1 : 0;
}
