/* Random programs of draws whose vertex shaders hash everything they get: attributes at locations 0 to 31, push constants,
 * a push descriptor and a buffer with a dynamic offset. Between draws only some of the state changes, so a driver that keeps a
 * table from the draw before too long, or fills in too little of it, gets a pixel wrong.
 *
 * usage: vulkan_vinput <driver.so> [programs=200] [seed=1] [draws=400]
 * VINPUT_COUNT=1: the indirect draws take their number from a buffer, with a maxDrawCount up to 300 above it.
 * VINPUT_EMPTY=1: three indirect draws, cycling empty first/middle/last/all, both indexed and not (use >=8 draws).
 * VINPUT_REBIND_STRIDES=1: repeat the same dynamic vertex buffer bindings before each draw.
 * This keeps the random program and CPU reference identical when testing stride state reuse.
 * VINPUT_RESUBMIT=1: first submit with eligible zero firstInstance values set to one,
 * then restore them and compare the second submission of the same command buffer to the CPU.
 * VINPUT_LARGE_INDEX=1: rebase direct indexed draws to firstIndex >= 65536 and vertexOffset -17.
 * One pixel (R32_UINT, 512x512) per vertex and instance. The CPU works out what each one has to be.
 * Prints the first wrong pixels of a program and VINPUT_RESULT programs=<n> bad=<n>.
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "vinput_spv.h"

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r_); exit(1); } } while (0)
#define FUNCS(F) \
   F(vkGetDeviceQueue) F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) F(vkAllocateMemory) F(vkBindBufferMemory) \
   F(vkMapMemory) F(vkCreateImage) F(vkGetImageMemoryRequirements) F(vkBindImageMemory) F(vkCreateImageView) \
   F(vkCreateCommandPool) F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) F(vkEndCommandBuffer) \
   F(vkCmdPipelineBarrier) F(vkCmdBeginRendering) F(vkCmdEndRendering) F(vkCmdCopyImageToBuffer) F(vkCmdCopyBuffer) \
   F(vkQueueSubmit) F(vkQueueWaitIdle) F(vkCreateShaderModule) F(vkCreateGraphicsPipelines) F(vkDestroyPipeline) \
   F(vkCreatePipelineLayout) F(vkCreateDescriptorSetLayout) F(vkCreateDescriptorPool) F(vkAllocateDescriptorSets) \
   F(vkUpdateDescriptorSets) F(vkCmdBindDescriptorSets) F(vkCmdBindPipeline) F(vkCmdBindVertexBuffers2) \
   F(vkCmdBindVertexBuffers) F(vkCmdBindIndexBuffer) F(vkCmdDraw) F(vkCmdDrawIndexed) F(vkCmdDrawIndirect) \
   F(vkCmdDrawIndexedIndirect) F(vkCmdDrawIndirectCount) F(vkCmdDrawIndexedIndirectCount) F(vkCmdPushConstants) F(vkCmdPushDescriptorSetKHR) F(vkCmdClearAttachments) \
   F(vkCmdSetViewport) F(vkCmdSetScissor) F(vkCmdSetVertexInputEXT)
#define F(n) static PFN_##n n;
FUNCS(F)
#undef F

#define W 512
#define VBS 8
#define PIPES 24
#define VBYTES (256u << 10)
#define HOST_BYTES (4u << 20)

static VkDevice device;
static VkQueue queue;
static VkPhysicalDeviceMemoryProperties mp;
static VkCommandBuffer cmd;
static uint32_t rng;
static uint32_t rnd(uint32_t n) { rng ^= rng << 13; rng ^= rng >> 17; rng ^= rng << 5; return n ? rng % n : rng; }

/* The same table as in vinput-build.sh. */
static const struct { const uint32_t *code; size_t size; uint32_t attrs, words; bool ubo, dyn; } shaders[] = {
#define S(n, a, w, u, d) {n##_spv, sizeof(n##_spv), a, w, u, d}
#define B(i) (1u << (i))
   S(v0, B(0), B(0) | B(1), false, false),
   S(v1, B(0) | B(1) | B(2), B(0) | B(2) | B(4) | B(5), true, false),
   S(v2, B(3) | B(16), B(30), true, false),
   S(v3, B(17) | B(31), B(1) | B(2) | B(3) | B(8) | B(9) | B(20), false, true),
   S(v4, B(5) | B(15) | B(16) | B(30), B(6) | B(7) | B(12), true, true),
   S(v5, 0xffu, 0, true, false),
   S(v6, 0, B(3) | B(29), true, false),
   S(v7, B(2) | B(9), B(0), false, false),
   S(v8, 0, 0x7fffffffu, true, true),
};
#define SHADERS (sizeof(shaders) / sizeof(shaders[0]))

/* Vertex input: what is static in a pipeline, or set by vkCmdSetVertexInputEXT. */
typedef struct {
   uint32_t attrs, bindings;               /* masks */
   struct { uint8_t binding, wide; uint16_t offset; } a[32];
   struct { bool instance; uint16_t stride, divisor; } b[VBS];
} Input;
typedef struct { VkPipeline p; uint32_t shader; Input in; bool dyn_stride, dyn_input; } Pipe;

static uint32_t type_of(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want) return t;
   fprintf(stderr, "no memory type\n");
   exit(1);
}
static VkBuffer buffer(VkDeviceSize size, void **map)
{
   VkBufferCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
               VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT};
   VkBuffer b;
   VkMemoryRequirements mr;
   VkDeviceMemory m;
   CHECK(vkCreateBuffer(device, &ci, NULL, &b));
   vkGetBufferMemoryRequirements(device, b, &mr);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size, .memoryTypeIndex =
      type_of(mr.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
   CHECK(vkAllocateMemory(device, &ai, NULL, &m));
   CHECK(vkBindBufferMemory(device, b, m, 0));
   CHECK(vkMapMemory(device, m, 0, VK_WHOLE_SIZE, 0, map));
   return b;
}

static void random_input(Input *in, uint32_t need, bool divisors)
{
   memset(in, 0, sizeof(*in));
   in->attrs = need;
   for (uint32_t i = rnd(4); i; i--) in->attrs |= 1u << rnd(32); /* some nobody reads */
   for (uint32_t b = 0; b < VBS; b++) {
      in->b[b].instance = rnd(3) == 0;
      in->b[b].divisor = in->b[b].instance && divisors && rnd(3) == 0 ? (uint16_t[]){0, 2, 3, 4}[rnd(4)] : 1;
      in->b[b].stride = rnd(8) == 0 ? 0 : 16 * (1 + rnd(4));
   }
   for (uint32_t i = 0; i < 32; i++) {
      if (!(in->attrs & (1u << i))) continue;
      in->a[i].binding = rnd(VBS);
      in->a[i].wide = rnd(2);
      in->a[i].offset = in->a[i].wide ? 0 : 4 * rnd(4); /* stays inside any stride but 0 */
      in->bindings |= 1u << in->a[i].binding;
   }
}

static VkShaderModule module(const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = size, .pCode = code};
   VkShaderModule m;
   CHECK(vkCreateShaderModule(device, &ci, NULL, &m));
   return m;
}

int main(int argc, char **argv)
{
   void *library = argc > 1 ? dlopen(argv[1], RTLD_NOW | RTLD_LOCAL) : NULL;
   if (!library) { fprintf(stderr, "usage: %s driver.so [programs] [seed] [draws] (%s)\n", argv[0], argc > 1 ? dlerror() : ""); return 2; }
   const uint32_t programs = argc > 2 ? strtoul(argv[2], NULL, 0) : 200, seed = argc > 3 ? strtoul(argv[3], NULL, 0) : 1;
   uint32_t draws = argc > 4 ? strtoul(argv[4], NULL, 0) : 400;
   if (draws > W * W / 128) draws = W * W / 128;
   PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
   PFN_vkCreateInstance create = NULL;
   if (!get) {
      hwvulkan_device_t *hal = NULL;
      hwvulkan_module_t *mod = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      if (!mod || mod->common.methods->open(&mod->common, HWVULKAN_DEVICE_0, (hw_device_t **)&hal)) return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create) create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "g2_vinput", .apiVersion = VK_API_VERSION_1_3};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   CHECK(create(&ici, NULL, &instance));
#define I(n) PFN_##n n = (PFN_##n)get(instance, #n)
   I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceMemoryProperties); I(vkCreateDevice); I(vkGetDeviceProcAddr);
   I(vkGetPhysicalDeviceFeatures2); I(vkGetPhysicalDeviceProperties2);
   uint32_t n = 1;
   VkPhysicalDevice physical;
   VkResult en = vkEnumeratePhysicalDevices(instance, &n, &physical);
   if (en != VK_SUCCESS && en != VK_INCOMPLETE) return 1;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceVertexAttributeDivisorPropertiesKHR divp = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_PROPERTIES_KHR};
   VkPhysicalDeviceProperties2 props = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &divp};
   vkGetPhysicalDeviceProperties2(physical, &props);
   VkPhysicalDeviceVertexInputDynamicStateFeaturesEXT vif = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_INPUT_DYNAMIC_STATE_FEATURES_EXT};
   VkPhysicalDeviceVertexAttributeDivisorFeaturesKHR divf = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VERTEX_ATTRIBUTE_DIVISOR_FEATURES_KHR, .pNext = &vif};
   VkPhysicalDeviceVulkan13Features v13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .pNext = &divf};
   VkPhysicalDeviceFeatures2 features = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &v13};
   vkGetPhysicalDeviceFeatures2(physical, &features);
   const bool divisors = divf.vertexAttributeInstanceRateDivisor && divf.vertexAttributeInstanceRateZeroDivisor;
   const bool multi = features.features.multiDrawIndirect && features.features.drawIndirectFirstInstance;
   const bool dynamic_input = vif.vertexInputDynamicState;
   if (props.properties.limits.maxVertexInputAttributes < 32) { fprintf(stderr, "fewer than 32 attributes\n"); return 1; }
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1, .pQueuePriorities = &prio};
   const char *exts[3] = {VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME};
   uint32_t ne = 1;
   if (divisors) exts[ne++] = VK_KHR_VERTEX_ATTRIBUTE_DIVISOR_EXTENSION_NAME;
   if (dynamic_input) exts[ne++] = VK_EXT_VERTEX_INPUT_DYNAMIC_STATE_EXTENSION_NAME;
   const bool counted = multi && getenv("VINPUT_COUNT");
   const bool empty = getenv("VINPUT_EMPTY") != NULL;
   if (empty && (!multi || draws < 8)) {
      fprintf(stderr, "VINPUT_EMPTY requires multi draw indirect and at least 8 draws\n");
      return 2;
   }
   const bool rebind_strides = getenv("VINPUT_REBIND_STRIDES") != NULL;
   const bool resubmit = getenv("VINPUT_RESUBMIT") != NULL;
   VkPhysicalDeviceVulkan12Features want12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .drawIndirectCount = counted};
   VkPhysicalDeviceVulkan13Features want13 = {.pNext = &want12, .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES, .dynamicRendering = VK_TRUE};
   divf.pNext = &want13;
   vif.pNext = divisors ? (void *)&divf : (void *)&want13;
   VkPhysicalDeviceFeatures2 want = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2,
      .pNext = dynamic_input ? (void *)&vif : divisors ? (void *)&divf : (void *)&want13,
      .features = {.multiDrawIndirect = multi, .drawIndirectFirstInstance = multi, .robustBufferAccess = features.features.robustBufferAccess}};
   VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &want, .queueCreateInfoCount = 1, .pQueueCreateInfos = &qi,
      .enabledExtensionCount = ne, .ppEnabledExtensionNames = exts};
   CHECK(vkCreateDevice(physical, &di, NULL, &device));
#define F(f) f = (PFN_##f)vkGetDeviceProcAddr(device, #f);
   FUNCS(F)
#undef F
   if (!vkCmdPushDescriptorSetKHR || !vkCmdBindVertexBuffers2 || !vkCmdBeginRendering) { fprintf(stderr, "functions missing\n"); return 1; }
   fprintf(stderr, "divisors %d (first instance %d), multi draw indirect %d, dynamic input %d\n", divisors,
           divp.supportsNonZeroFirstInstance, multi, dynamic_input);
   vkGetDeviceQueue(device, 0, 0, &queue);

   VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool cp;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &cp));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cp, .commandBufferCount = 1};
   CHECK(vkAllocateCommandBuffers(device, &cai, &cmd));

   /* What the shaders read: one buffer of random words for the vertices, one for the uniforms, indices, indirect draws, results. */
   uint32_t *vb_map, *ub_map, *ib_map, *arg_map, *back_map;
   const uint32_t index_base = getenv("VINPUT_LARGE_INDEX") ? 65536 : 0;
   VkBuffer vb = buffer(VBYTES, (void **)&vb_map), ub = buffer(65536, (void **)&ub_map);
   VkBuffer ib = buffer((index_base + 1024) * sizeof(*ib_map), (void **)&ib_map);
   VkBuffer args = buffer(1u << 20, (void **)&arg_map), back = buffer(HOST_BYTES, (void **)&back_map);
   rng = 0x2545f491u;
   for (uint32_t i = 0; i < VBYTES / 4; i++) vb_map[i] = rnd(0);
   for (uint32_t i = 0; i < 16384; i++) ub_map[i] = rnd(0);
   for (uint32_t i = 0; i < 1024; i++) ib_map[i] = rnd(8);
   if (index_base)
      for (uint32_t i = 0; i < 1024; i++) ib_map[index_base + i] = ib_map[i] + 17;

   VkImageCreateInfo ii = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R32_UINT,
      .extent = {W, W, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT};
   VkImage image;
   CHECK(vkCreateImage(device, &ii, NULL, &image));
   VkMemoryRequirements mr;
   vkGetImageMemoryRequirements(device, image, &mr);
   VkMemoryAllocateInfo mai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = type_of(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
   VkDeviceMemory im;
   CHECK(vkAllocateMemory(device, &mai, NULL, &im));
   CHECK(vkBindImageMemory(device, image, im, 0));
   VkImageViewCreateInfo ivi = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
      .format = ii.format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   VkImageView view;
   CHECK(vkCreateImageView(device, &ivi, NULL, &view));

   VkDescriptorSetLayoutBinding lb = {0, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 1, VK_SHADER_STAGE_VERTEX_BIT, NULL};
   VkDescriptorSetLayoutCreateInfo li = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 1, .pBindings = &lb};
   VkDescriptorSetLayout sl[2];
   CHECK(vkCreateDescriptorSetLayout(device, &li, NULL, &sl[0]));
   li.flags = 0;
   lb.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
   CHECK(vkCreateDescriptorSetLayout(device, &li, NULL, &sl[1]));
   VkDescriptorPoolSize ps = {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, 1};
   VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &ps};
   VkDescriptorPool dp;
   CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &dp));
   VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1, .pSetLayouts = &sl[1]};
   VkDescriptorSet ds;
   CHECK(vkAllocateDescriptorSets(device, &dai, &ds));
   VkDescriptorBufferInfo dbi = {ub, 0, 16};
   VkWriteDescriptorSet wd = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC, .pBufferInfo = &dbi};
   vkUpdateDescriptorSets(device, 1, &wd, 0, NULL);
   VkPushConstantRange pr = {VK_SHADER_STAGE_VERTEX_BIT, 0, 128};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 2, .pSetLayouts = sl,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &pr};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkShaderModule vs[SHADERS], fs = module(fs_spv, sizeof(fs_spv));
   for (uint32_t i = 0; i < SHADERS; i++) vs[i] = module(shaders[i].code, shaders[i].size);

   static uint32_t want_px[W * W];
   uint32_t bad_programs = 0;
   uint32_t restored_draws = 0;
   for (uint32_t prog = 0; prog < programs; prog++) {
      rng = (seed + prog) * 2654435761u | 1u;
      for (int i = 0; i < 8; i++) rnd(0);
      Pipe pipes[PIPES];
      const uint32_t np = 1 + rnd(PIPES);
      for (uint32_t i = 0; i < np; i++) {
         Pipe *p = &pipes[i];
         p->shader = rnd(SHADERS);
         /* Often the same vertex input as another pipeline, as an application has it. */
         if (i && rnd(3) == 0) { const Pipe *q = &pipes[rnd(i)]; p->shader = q->shader; p->in = q->in; }
         else random_input(&p->in, shaders[p->shader].attrs, divisors);
         p->dyn_input = dynamic_input && rnd(3) == 0;
         p->dyn_stride = p->dyn_input || rnd(2);
         VkVertexInputAttributeDescription ad[32];
         VkVertexInputBindingDescription bd[VBS];
         VkVertexInputBindingDivisorDescriptionKHR dd[VBS];
         uint32_t na = 0, nb = 0, nd = 0;
         for (uint32_t a = 0; a < 32; a++)
            if (p->in.attrs & (1u << a)) ad[na++] = (VkVertexInputAttributeDescription){a, p->in.a[a].binding,
               p->in.a[a].wide ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32_UINT, p->in.a[a].offset};
         for (uint32_t b = 0; b < VBS; b++) {
            if (!(p->in.bindings & (1u << b))) continue;
            bd[nb++] = (VkVertexInputBindingDescription){b, p->in.b[b].stride, p->in.b[b].instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX};
            if (p->in.b[b].instance && p->in.b[b].divisor != 1) dd[nd++] = (VkVertexInputBindingDivisorDescriptionKHR){b, p->in.b[b].divisor};
         }
         VkPipelineVertexInputDivisorStateCreateInfoKHR ddi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_DIVISOR_STATE_CREATE_INFO_KHR,
            .vertexBindingDivisorCount = nd, .pVertexBindingDivisors = dd};
         VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, .pNext = nd ? &ddi : NULL,
            .vertexBindingDescriptionCount = nb, .pVertexBindingDescriptions = bd, .vertexAttributeDescriptionCount = na, .pVertexAttributeDescriptions = ad};
         VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, .topology = VK_PRIMITIVE_TOPOLOGY_POINT_LIST};
         VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
         VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO, .lineWidth = 1.0f};
         VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO, .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
         VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
         VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &ba};
         VkDynamicState dyn[4] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
         uint32_t ndyn = 2;
         if (p->dyn_input) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_EXT;
         else if (p->dyn_stride) dyn[ndyn++] = VK_DYNAMIC_STATE_VERTEX_INPUT_BINDING_STRIDE;
         VkPipelineDynamicStateCreateInfo dsi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = ndyn, .pDynamicStates = dyn};
         VkPipelineShaderStageCreateInfo st[2] = {
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs[p->shader], .pName = "main"},
            {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
         VkPipelineRenderingCreateInfo ri = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &ii.format};
         VkGraphicsPipelineCreateInfo gi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &ri, .stageCount = 2, .pStages = st,
            .pVertexInputState = &vi, .pInputAssemblyState = &ia, .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms,
            .pColorBlendState = &cb, .pDynamicState = &dsi, .layout = layout};
         CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gi, NULL, &p->p));
      }

      memset(want_px, 0, sizeof(want_px));
      VkCommandBufferBeginInfo bi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
      CHECK(vkBeginCommandBuffer(cmd, &bi));
      VkImageMemoryBarrier ib0 = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .newLayout = VK_IMAGE_LAYOUT_GENERAL, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &ib0);
      VkRenderingAttachmentInfo ra = {.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = view, .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
      VkRenderingInfo rinfo = {.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {W, W}}, .layerCount = 1,
         .colorAttachmentCount = 1, .pColorAttachments = &ra};
      vkCmdBeginRendering(cmd, &rinfo);
      ra.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
      const VkViewport vpt = {0, 0, W, W, 0, 1};
      const VkRect2D sc = {{0, 0}, {W, W}};
      vkCmdSetViewport(cmd, 0, 1, &vpt);
      vkCmdSetScissor(cmd, 0, 1, &sc);
      vkCmdBindIndexBuffer(cmd, ib, 0, VK_INDEX_TYPE_UINT32);

      /* The state as the application left it. */
      const Pipe *cur = NULL;
      uint32_t offs[VBS], strides[VBS], push[32], ubo_at = 0, dyn_at = 0, arg_at = 0;
      uint32_t restore[3 * (W * W / 128)], restore_count = 0;
      Input live;
      bool strides_live = false; /* the dynamic strides hold what strides[] says */
      memset(&live, 0, sizeof(live));
      memset(push, 0, sizeof(push));
      for (uint32_t b = 0; b < VBS; b++) { offs[b] = 16 * rnd(1024); strides[b] = 16 * rnd(4); }
      const VkBuffer vbs[VBS] = {vb, vb, vb, vb, vb, vb, vb, vb};
      VkDeviceSize o64[VBS], s64[VBS];
      bool vb_bound = false, ds_bound = false, ubo_bound = false;
#define PUSH_UBO() do { VkDescriptorBufferInfo pbi = {ub, ubo_at, 16}; VkWriteDescriptorSet pw = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, \
         .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, .pBufferInfo = &pbi}; \
         vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &pw); ubo_bound = true; } while (0)

      for (uint32_t d = 0; d < draws; d++) {
         if (!cur || rnd(3) == 0) {
            cur = &pipes[rnd(np)];
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, cur->p);
            if (!cur->dyn_stride) strides_live = false; /* static strides overwrite them */
            if (cur->dyn_input) {
               VkVertexInputBindingDescription2EXT bd[VBS];
               VkVertexInputAttributeDescription2EXT ad[32];
               uint32_t na = 0, nb = 0;
               for (uint32_t b = 0; b < VBS; b++)
                  if (cur->in.bindings & (1u << b)) bd[nb++] = (VkVertexInputBindingDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,
                     .binding = b, .stride = cur->in.b[b].stride, .inputRate = cur->in.b[b].instance ? VK_VERTEX_INPUT_RATE_INSTANCE : VK_VERTEX_INPUT_RATE_VERTEX,
                     .divisor = cur->in.b[b].instance ? cur->in.b[b].divisor : 1};
               for (uint32_t a = 0; a < 32; a++)
                  if (cur->in.attrs & (1u << a)) ad[na++] = (VkVertexInputAttributeDescription2EXT){.sType = VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,
                     .location = a, .binding = cur->in.a[a].binding, .format = cur->in.a[a].wide ? VK_FORMAT_R32G32B32A32_UINT : VK_FORMAT_R32_UINT,
                     .offset = cur->in.a[a].offset};
               vkCmdSetVertexInputEXT(cmd, nb, bd, na, ad);
               strides_live = false;
            }
            live = cur->in;
         }
         const bool stride_dyn = cur->dyn_stride && !cur->dyn_input;
         const uint32_t what = rnd(8);
         if (!vb_bound || (stride_dyn && !strides_live) || what < 3) {
            /* All of them, or a few; now and then exactly what is bound already. */
            uint32_t first = 0, count = VBS;
            if (vb_bound && (strides_live || !stride_dyn)) { first = rnd(VBS); count = 1 + rnd(VBS - first); }
            for (uint32_t b = first; b < first + count; b++) {
               if (what != 0) offs[b] = 16 * rnd(1024);
               if (what == 1 && stride_dyn) strides[b] = 16 * rnd(4);
            }
            for (uint32_t b = 0; b < VBS; b++) { o64[b] = offs[b]; s64[b] = strides[b]; }
            if (stride_dyn) { vkCmdBindVertexBuffers2(cmd, first, count, vbs + first, o64 + first, NULL, s64 + first); strides_live |= count == VBS; }
            else vkCmdBindVertexBuffers(cmd, first, count, vbs + first, o64 + first);
            vb_bound = true;
         }
         if (!ubo_bound || rnd(3) == 0) { ubo_at = 256 * rnd(256); PUSH_UBO(); }
         if (!ds_bound || rnd(5) == 0) {
            dyn_at = 256 * rnd(256);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &ds, 1, &dyn_at);
            ds_bound = true;
         }
         /* o64 and s64 mirror all bindings, even after a partial update. */
         if (stride_dyn && rebind_strides)
            vkCmdBindVertexBuffers2(cmd, 0, VBS, vbs, o64, NULL, s64);
         push[0] = d * 128;
         vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 0, 4, push);
         if (d == 0 || rnd(3) == 0) {
            uint32_t w = d ? 1 + rnd(31) : 1, c = d ? 1 + rnd(32 - w) : 31;
            for (uint32_t i = w; i < w + c; i++) push[i] = rnd(0);
            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_VERTEX_BIT, 4 * w, 4 * c, push + w);
         }

         struct { uint32_t vertices, instances, first_vertex, first_instance; int32_t base; } sub[3];
         const bool indexed = empty ? (d / 4) % 2 : rnd(2), indirect = empty || rnd(4) == 0;
         const uint32_t subs = empty ? 3 : indirect && multi ? 1 + rnd(3) : 1;
         bool other_divisor = false;
         for (uint32_t b = 0; b < VBS; b++) other_divisor |= (live.bindings & (1u << b)) && live.b[b].instance && live.b[b].divisor != 1;
         const bool first_ok = !(other_divisor && !divp.supportsNonZeroFirstInstance) && !(indirect && !multi);
         for (uint32_t s = 0; s < subs; s++) {
            sub[s].instances = 1 + rnd(8);
            sub[s].first_instance = first_ok && rnd(2) ? rnd(8) : 0;
            if (empty) {
               if (d % 4 == 3 || s == d % 4) sub[s].instances = 0;
               sub[s].first_instance = first_ok ? s + 1 : 0;
               if (resubmit && s == (d + 1) % 3)
                  sub[s].first_instance = 0;
            }
            if (indexed) { sub[s].vertices = 1 + rnd(8); sub[s].first_vertex = rnd(1000); sub[s].base = 0; }
            else { sub[s].first_vertex = rnd(8); sub[s].vertices = 1 + rnd(8 - sub[s].first_vertex); sub[s].base = 0; }
         }
         if (indirect) {
            const uint32_t at = arg_at;
            for (uint32_t s = 0; s < subs; s++) {
               uint32_t *a = arg_map + arg_at;
               a[0] = sub[s].vertices; a[1] = sub[s].instances; a[2] = sub[s].first_vertex;
               if (indexed) { a[3] = 0; a[4] = sub[s].first_instance; } else a[3] = sub[s].first_instance;
               if (resubmit && first_ok && sub[s].instances && !sub[s].first_instance) {
                  uint32_t word = arg_at + (indexed ? 4 : 3);
                  restore[restore_count++] = word;
                  arg_map[word] = 1;
               }
               arg_at += 5;
            }
            const uint32_t most = counted ? subs + rnd(300) : 0;
            if (counted) arg_map[arg_at++] = subs;
            if (counted && indexed) vkCmdDrawIndexedIndirectCount(cmd, args, 4 * at, args, 4 * (arg_at - 1), most, 20);
            else if (counted) vkCmdDrawIndirectCount(cmd, args, 4 * at, args, 4 * (arg_at - 1), most, 20);
            else if (indexed) vkCmdDrawIndexedIndirect(cmd, args, 4 * at, subs, 20);
            else vkCmdDrawIndirect(cmd, args, 4 * at, subs, 20);
         } else if (indexed) vkCmdDrawIndexed(cmd, sub[0].vertices, sub[0].instances, index_base + sub[0].first_vertex,
                                              index_base ? -17 : 0, sub[0].first_instance);
         else vkCmdDraw(cmd, sub[0].vertices, sub[0].instances, sub[0].first_vertex, sub[0].first_instance);

         for (uint32_t s = 0; s < subs; s++) {
            for (uint32_t i = 0; i < sub[s].instances; i++) {
               for (uint32_t v = 0; v < sub[s].vertices; v++) {
                  const uint32_t vertex = indexed ? ib_map[sub[s].first_vertex + v] : sub[s].first_vertex + v;
                  const uint32_t inst = sub[s].first_instance + i;
                  uint32_t h = 0x811c9dc5u;
                  for (uint32_t a = 0; a < 32; a++) {
                     if (!(shaders[cur->shader].attrs & (1u << a))) continue;
                     const uint32_t b = live.a[a].binding, dv = live.b[b].divisor;
                     const uint32_t at = live.b[b].instance ? sub[s].first_instance + (dv ? i / dv : 0) : vertex;
                     const uint32_t *w = vb_map + (offs[b] + live.a[a].offset + at * (stride_dyn ? strides[b] : live.b[b].stride)) / 4;
                     h = (h ^ (w[0] + (live.a[a].wide ? w[3] : 1u) * 0x9e3779b1u + a)) * 0x01000193u;
                  }
                  for (uint32_t w = 0; w < 31; w++)
                     if (shaders[cur->shader].words & (1u << w)) h = (h ^ push[w + 1]) * 0x01000193u;
                  if (shaders[cur->shader].ubo) h = (h ^ ub_map[ubo_at / 4] ^ ub_map[ubo_at / 4 + 3]) * 0x01000193u;
                  if (shaders[cur->shader].dyn) h = (h ^ ub_map[dyn_at / 4 + 1]) * 0x01000193u;
                  want_px[push[0] + inst * 8 + vertex] = h | 1u;
               }
            }
         }

         /* Work of the driver's own in between: it borrows the state and has to put it back. */
         const uint32_t between = rnd(40);
         if (between < 2) {
            const uint32_t y = d * 128 / W, x = d * 128 % W, v = rnd(0);
            const VkClearAttachment ca = {VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color.uint32 = {v}}};
            const VkClearRect cr = {{{x, y}, {16, 1}}, 0, 1};
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
            for (uint32_t i = 0; i < 16; i++) want_px[d * 128 + i] = v;
         } else if (between == 2) {
            vkCmdEndRendering(cmd);
            const VkBufferCopy bc = {0, HOST_BYTES / 2, 4096};
            vkCmdCopyBuffer(cmd, ub, back, 1, &bc);
            VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
            vkCmdBeginRendering(cmd, &rinfo);
         }
      }
      vkCmdEndRendering(cmd);
      VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      VkBufferImageCopy rc = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {W, W, 1}};
      vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_GENERAL, back, 1, &rc);
      mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
      mb.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      CHECK(vkEndCommandBuffer(cmd));
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1, .pCommandBuffers = &cmd};
      if (resubmit) {
         CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
         CHECK(vkQueueWaitIdle(queue));
         for (uint32_t i = 0; i < restore_count; i++)
            arg_map[restore[i]] = 0;
         restored_draws += restore_count;
      }
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
      CHECK(vkQueueWaitIdle(queue));
      uint32_t wrong = 0;
      for (uint32_t i = 0; i < W * W; i++) {
         if (back_map[i] == want_px[i]) continue;
         if (!wrong++) printf("seed %u: draw %u pixel %u is %08x, not %08x\n", seed + prog, i / 128, i % 128, back_map[i], want_px[i]);
      }
      if (wrong) { bad_programs++; printf("seed %u: %u wrong\n", seed + prog, wrong); }
      for (uint32_t i = 0; i < np; i++) vkDestroyPipeline(device, pipes[i].p, NULL);
   }
   if (resubmit)
      printf("VINPUT_RESUBMIT nonempty_first_instance_1_to_0=%u\n", restored_draws);
   printf("VINPUT_RESULT programs=%u bad=%u\n", programs, bad_programs);
   return bad_programs != 0;
}
