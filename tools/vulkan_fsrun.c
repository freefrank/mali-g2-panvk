/* Runs one fragment shader, given as a SPIR-V file, over a full-screen triangle, or one compute
 * shader over a target of the given size. The descriptor layout, push-constant range, entry point
 * and colour outputs are read from the module, so a shader taken from an application (for example
 * out of Lost Odyssey's builtin_v*_spirv.lostore) runs without a matching host. Meant for three
 * things: tracing how the vendor driver compiles a shader (LD_PRELOAD=libtrace_ioctl.so),
 * comparing the image two drivers or two compiler settings produce, and timing one shader with
 * chosen inputs.
 *
 * usage: vulkan_fsrun <driver.so> <shader.spv> <w> <h> <frames> [rt0 VkFormat [rt1 ...]]
 *   Fragment: colour targets default to 97 (R16G16B16A16_SFLOAT). The shader may only read
 *   gl_FragCoord (no varyings); images must be 2D.
 *   Compute: every storage image is w x h (format from FSRUN_TEX_FORMAT_b<N>), the first one is
 *   the target that is hashed, and each pass dispatches ceil(w / local x) by ceil(h / local y)
 *   groups.
 * Environment (b<N> is the binding number, set 0 unless FSRUN_SET is given):
 *   FSRUN_TEX_SIZE=WxH        size of every sampled image (default: the target size)
 *   FSRUN_TEX_FORMAT_b<N>=F   VkFormat of that image: 97 RGBA16F (default), 100 R32F, 37 RGBA8,
 *                             109 RGBA32F, 103 RG32F
 *   FSRUN_TEX_MODE_b<N>=M     0 smooth pattern plus noise in [0.05, 0.95] (default), 1 constant
 *                             0.5, 2 depth-like: ramp across x with steps
 *   FSRUN_UBO_b<N>=file       contents of that uniform buffer (default zero)
 *   FSRUN_PUSH=file           push-constant bytes (default zero)
 *   FSRUN_VS=file             vertex shader to use in place of the built-in full-screen
 *                             triangle, for a fragment shader that reads varyings (for example
 *                             fixtures/fsrun_vary16.vert: a vec4 at each of locations 0-15)
 *   FSRUN_PASSES=n            render passes per submission (default 1)
 *   FSRUN_DUMP=file           write target 0 of the last frame to a file (raw texels)
 * Prints FSRUN_RESULT ... frame_us=<median wall time of submit + wait> hash=<FNV of target 0>.
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "ird_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

#define MAX_BINDINGS 32
#define MAX_RT 4

enum { OpName = 5, OpEntryPoint = 15, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23,
       OpTypeMatrix = 24, OpTypeImage = 25, OpTypeSampler = 26, OpTypeSampledImage = 27,
       OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpTypePointer = 32,
       OpConstant = 43, OpVariable = 59, OpDecorate = 71, OpMemberDecorate = 72 };
enum { DecBlock = 2, DecBufferBlock = 3, DecArrayStride = 6, DecBuiltIn = 11, DecLocation = 30,
       DecBinding = 33, DecDescriptorSet = 34, DecOffset = 35 };
enum { ScUniformConstant = 0, ScInput = 1, ScUniform = 2, ScOutput = 3, ScPushConstant = 9,
       ScStorageBuffer = 12 };

static const uint32_t *spv;
static uint32_t spv_words, spv_bound;
static uint32_t *def; /* id -> word index of the instruction that defines it */

static uint32_t
decoration(uint32_t id, uint32_t dec, uint32_t missing)
{
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16)
      if ((spv[i] & 0xffff) == OpDecorate && spv[i + 1] == id && spv[i + 2] == dec)
         return (spv[i] >> 16) > 3 ? spv[i + 3] : 1;
   return missing;
}

static uint32_t
member_offset(uint32_t id, uint32_t member)
{
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16)
      if ((spv[i] & 0xffff) == OpMemberDecorate && spv[i + 1] == id && spv[i + 2] == member &&
          spv[i + 3] == DecOffset)
         return spv[i + 4];
   return 0;
}

static uint32_t
type_size(uint32_t id)
{
   const uint32_t *t = &spv[def[id]];
   switch (t[0] & 0xffff) {
   case OpTypeInt: case OpTypeFloat: return t[2] / 8;
   case OpTypeVector: case OpTypeMatrix: return t[3] * type_size(t[2]);
   case OpTypeArray: {
      uint32_t stride = decoration(id, DecArrayStride, 0);
      return spv[def[t[3]] + 3] * (stride ? stride : type_size(t[2]));
   }
   case OpTypeRuntimeArray: return decoration(id, DecArrayStride, 16);
   case OpTypeStruct: {
      uint32_t size = 0;
      for (uint32_t m = 0; m + 2 < (t[0] >> 16); m++) {
         uint32_t end = member_offset(id, m) + type_size(t[2 + m]);
         if (end > size) size = end;
      }
      return size;
   }
   default: return 0;
   }
}

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp->memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp->memoryTypes[t].propertyFlags & want) == want)
         return t;
   return 0;
}

static void *
read_file(const char *path, size_t *size)
{
   FILE *f = fopen(path, "rb");
   if (!f) { perror(path); exit(1); }
   fseek(f, 0, SEEK_END);
   *size = ftell(f);
   fseek(f, 0, SEEK_SET);
   void *data = malloc(*size ? *size : 1);
   if (fread(data, 1, *size, f) != *size) { perror(path); exit(1); }
   fclose(f);
   return data;
}

static const char *
env_b(const char *prefix, uint32_t binding)
{
   char name[64];
   snprintf(name, sizeof(name), "%s_b%u", prefix, binding);
   return getenv(name);
}

static uint16_t
half(float f)
{
   uint32_t x;
   memcpy(&x, &f, 4);
   uint32_t sign = (x >> 16) & 0x8000, mant = x & 0x7fffff;
   int exp = (int)((x >> 23) & 0xff) - 127 + 15;
   if (exp <= 0) return sign;
   if (exp >= 31) return sign | 0x7c00;
   return sign | (exp << 10) | (mant >> 13);
}

static uint32_t
bytes_per_texel(VkFormat f)
{
   switch (f) {
   case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT: return 4;
   case VK_FORMAT_R16_SFLOAT: return 2;
   case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
   case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
   default: return 0;
   }
}

static float
pattern(uint32_t x, uint32_t y, uint32_t c, uint32_t binding, uint32_t mode, uint32_t w)
{
   if (mode == 1)
      return 0.5f;
   uint32_t n = x * 0x9e3779b1u ^ y * 0x85ebca77u ^ (c + 4 * binding) * 0xc2b2ae3du;
   n ^= n >> 16; n *= 0x7feb352du; n ^= n >> 15; n *= 0x846ca68bu; n ^= n >> 16;
   float noise = (float)(n & 0xffff) / 65535.0f;
   if (mode == 2) /* depth: ramp with steps every 97 px, a little noise */
      return 0.2f + 0.6f * (float)(x / 97 * 97) / (float)w + 0.002f * noise;
   float s = sinf((float)x * 0.013f + (float)(c + binding)) * cosf((float)y * 0.017f - (float)c);
   return 0.5f + 0.4f * s + 0.05f * (noise - 0.5f);
}

static void
fill(uint8_t *out, VkFormat f, uint32_t w, uint32_t h, uint32_t binding, uint32_t mode)
{
   for (uint32_t y = 0; y < h; y++)
      for (uint32_t x = 0; x < w; x++) {
         float v[4];
         for (uint32_t c = 0; c < 4; c++)
            v[c] = pattern(x, y, c, binding, mode, w);
         switch (f) {
         case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB:
            for (uint32_t c = 0; c < 4; c++) *out++ = (uint8_t)(v[c] * 255.0f + 0.5f);
            break;
         case VK_FORMAT_R32_SFLOAT: memcpy(out, v, 4); out += 4; break;
         case VK_FORMAT_R32G32_SFLOAT: memcpy(out, v, 8); out += 8; break;
         case VK_FORMAT_R32G32B32A32_SFLOAT: memcpy(out, v, 16); out += 16; break;
         case VK_FORMAT_R16G16B16A16_SFLOAT:
            for (uint32_t c = 0; c < 4; c++) { uint16_t hv = half(v[c]); memcpy(out, &hv, 2); out += 2; }
            break;
         default: { uint32_t zero = 0; memcpy(out, &zero, bytes_per_texel(f)); out += bytes_per_texel(f); }
         }
      }
}

static int
compare_double(const void *a, const void *b)
{
   double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

struct binding {
   uint32_t binding, count;
   VkDescriptorType type;
   uint32_t size; /* buffers */
};

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 6) {
      fprintf(stderr, "usage: %s driver.so shader.spv w h frames [rt formats]\n", argv[0]);
      return 2;
   }
   uint32_t w = strtoul(argv[3], NULL, 10), h = strtoul(argv[4], NULL, 10);
   uint32_t frames = strtoul(argv[5], NULL, 10);
   if (frames < 1) frames = 1;
   uint32_t passes = getenv("FSRUN_PASSES") ? strtoul(getenv("FSRUN_PASSES"), NULL, 10) : 1;
   uint32_t want_set = getenv("FSRUN_SET") ? strtoul(getenv("FSRUN_SET"), NULL, 10) : 0;
   uint32_t tex_w = w, tex_h = h;
   if (getenv("FSRUN_TEX_SIZE"))
      sscanf(getenv("FSRUN_TEX_SIZE"), "%ux%u", &tex_w, &tex_h);

   size_t spv_size;
   spv = read_file(argv[2], &spv_size);
   spv_words = spv_size / 4;
   if (spv_words < 5 || spv[0] != 0x07230203) { fprintf(stderr, "not SPIR-V\n"); return 1; }
   spv_bound = spv[3];
   def = calloc(spv_bound, sizeof(*def));
   const char *entry = NULL;
   int compute = 0;
   uint32_t local[3] = {1, 1, 1};
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16) {
      uint32_t op = spv[i] & 0xffff;
      if (!(spv[i] >> 16)) { fprintf(stderr, "bad SPIR-V\n"); return 1; }
      if (op >= OpTypeInt && op <= OpTypePointer && op != 31) def[spv[i + 1]] = i;
      if (op == OpConstant || op == OpVariable) def[spv[i + 2]] = i;
      if (op == OpEntryPoint && (spv[i + 1] == 4 || spv[i + 1] == 5) && !entry) {
         entry = (const char *)&spv[i + 3];
         compute = spv[i + 1] == 5;
      }
      if (op == 16 /* OpExecutionMode */ && spv[i + 2] == 17 /* LocalSize */)
         memcpy(local, &spv[i + 3], sizeof(local));
   }
   if (!entry) { fprintf(stderr, "no fragment or compute entry point\n"); return 1; }
   const VkShaderStageFlags stage = compute ? VK_SHADER_STAGE_COMPUTE_BIT : VK_SHADER_STAGE_FRAGMENT_BIT;
   const VkPipelineStageFlags shader_stage =
      compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
   const VkPipelineBindPoint bind_point =
      compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;

   struct binding bindings[MAX_BINDINGS];
   uint32_t n_bindings = 0, push_size = 0, n_rt = 0;
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16) {
      if ((spv[i] & 0xffff) != OpVariable)
         continue;
      uint32_t id = spv[i + 2], sc = spv[i + 3];
      uint32_t type = spv[def[spv[i + 1]] + 3];
      if (sc == ScOutput) {
         uint32_t loc = decoration(id, DecLocation, ~0u);
         if (loc != ~0u && loc + 1 > n_rt) n_rt = loc + 1;
      } else if (sc == ScInput) {
         if (decoration(id, DecBuiltIn, ~0u) == ~0u)
            fprintf(stderr, "warning: varying input at location %u is not driven\n",
                    decoration(id, DecLocation, 0));
      } else if (sc == ScPushConstant) {
         push_size = (type_size(type) + 3) & ~3u;
      } else if (sc == ScUniformConstant || sc == ScUniform || sc == ScStorageBuffer) {
         if (decoration(id, DecDescriptorSet, 0) != want_set) {
            fprintf(stderr, "variable in set %u ignored\n", decoration(id, DecDescriptorSet, 0));
            continue;
         }
         struct binding *b = &bindings[n_bindings++];
         b->binding = decoration(id, DecBinding, 0);
         b->count = 1;
         b->size = 0;
         while ((spv[def[type]] & 0xffff) == OpTypeArray) {
            b->count *= spv[def[spv[def[type] + 3]] + 3];
            type = spv[def[type] + 2];
         }
         const uint32_t *t = &spv[def[type]];
         switch (t[0] & 0xffff) {
         case OpTypeImage:
            if (t[3] != 1) { fprintf(stderr, "binding %u: only 2D images\n", b->binding); return 1; }
            b->type = t[7] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            break;
         case OpTypeSampler: b->type = VK_DESCRIPTOR_TYPE_SAMPLER; break;
         case OpTypeSampledImage: b->type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; break;
         case OpTypeStruct:
            b->type = sc == ScStorageBuffer || decoration(type, DecBufferBlock, 0)
                         ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            b->size = type_size(type);
            break;
         default: fprintf(stderr, "binding %u: unsupported type\n", b->binding); return 1;
         }
      }
   }
   if (n_rt < 1) n_rt = 1;
   if (compute) n_rt = 0; /* the first storage image is the target */
   if (n_rt > MAX_RT) { fprintf(stderr, "too many colour outputs\n"); return 1; }
   VkFormat rt_format[MAX_RT];
   for (uint32_t i = 0; i < n_rt; i++)
      rt_format[i] = argc > 6 + (int)i ? strtoul(argv[6 + i], NULL, 10) : VK_FORMAT_R16G16B16A16_SFLOAT;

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
      .pApplicationName = "g2_fsrun", .apiVersion = VK_API_VERSION_1_1};
   VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application};
   VkInstance instance;
   CHECK(create(&instance_info, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkGetPhysicalDeviceProperties);
   LOAD(vkGetPhysicalDeviceMemoryProperties);
   LOAD(vkGetPhysicalDeviceFeatures);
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
   VkPhysicalDeviceFeatures features;
   vkGetPhysicalDeviceFeatures(physical, &features);
   features.robustBufferAccess = VK_FALSE;
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info, .pEnabledFeatures = &features};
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
   DLOAD(vkCmdPipelineBarrier); DLOAD(vkCmdCopyImageToBuffer); DLOAD(vkCmdCopyBufferToImage);
   DLOAD(vkCreateFence); DLOAD(vkResetFences); DLOAD(vkQueueSubmit); DLOAD(vkWaitForFences);
   DLOAD(vkCreateComputePipelines); DLOAD(vkCmdDispatch);

#define BUFFER(buf, mapped, bytes, use) \
   VkBuffer buf; uint8_t *mapped; do { \
      VkBufferCreateInfo bi_ = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (bytes), .usage = (use)}; \
      CHECK(vkCreateBuffer(device, &bi_, NULL, &buf)); \
      VkMemoryRequirements req_; vkGetBufferMemoryRequirements(device, buf, &req_); \
      VkMemoryAllocateInfo ai_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, \
         .allocationSize = req_.size, .memoryTypeIndex = memory_type(&mp, req_.memoryTypeBits, \
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)}; \
      VkDeviceMemory mem_; CHECK(vkAllocateMemory(device, &ai_, NULL, &mem_)); \
      CHECK(vkBindBufferMemory(device, buf, mem_, 0)); \
      CHECK(vkMapMemory(device, mem_, 0, VK_WHOLE_SIZE, 0, (void **)&mapped)); } while (0)
#define IMAGE(img, view, fmt, iw, ih, use) do { \
      VkImageCreateInfo ii_ = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, \
         .imageType = VK_IMAGE_TYPE_2D, .format = (fmt), .extent = {(iw), (ih), 1}, .mipLevels = 1, \
         .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, \
         .usage = (use)}; \
      CHECK(vkCreateImage(device, &ii_, NULL, &img)); \
      VkMemoryRequirements req_; vkGetImageMemoryRequirements(device, img, &req_); \
      VkMemoryAllocateInfo ai_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, \
         .allocationSize = req_.size, .memoryTypeIndex = memory_type(&mp, req_.memoryTypeBits, \
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)}; \
      VkDeviceMemory mem_; CHECK(vkAllocateMemory(device, &ai_, NULL, &mem_)); \
      CHECK(vkBindImageMemory(device, img, mem_, 0)); \
      VkImageViewCreateInfo vi_ = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, \
         .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = (fmt), \
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}}; \
      CHECK(vkCreateImageView(device, &vi_, NULL, &view)); } while (0)

   /* Colour targets. */
   VkImage rt[MAX_RT];
   VkImageView rt_view[MAX_RT];
   VkAttachmentDescription att[MAX_RT];
   VkAttachmentReference ref[MAX_RT];
   for (uint32_t i = 0; i < n_rt; i++) {
      IMAGE(rt[i], rt_view[i], rt_format[i], w, h,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
            VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
      att[i] = (VkAttachmentDescription){.format = rt_format[i], .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
      ref[i] = (VkAttachmentReference){i, VK_IMAGE_LAYOUT_GENERAL};
   }
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = n_rt, .pColorAttachments = ref};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = n_rt, .pAttachments = att, .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass rp = VK_NULL_HANDLE;
   if (!compute)
      CHECK(vkCreateRenderPass(device, &rpi, NULL, &rp));
   VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = rp, .attachmentCount = n_rt, .pAttachments = rt_view,
      .width = w, .height = h, .layers = 1};
   VkFramebuffer fb = VK_NULL_HANDLE;
   if (!compute)
      CHECK(vkCreateFramebuffer(device, &fi, NULL, &fb));
   /* What is read back: colour target 0, or the first storage image of a compute shader. */
   VkImage out_image = compute ? VK_NULL_HANDLE : rt[0];
   VkFormat out_format = compute ? VK_FORMAT_UNDEFINED : rt_format[0];

   /* Descriptors. */
   VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   VkSampler sampler;
   CHECK(vkCreateSampler(device, &sci, NULL, &sampler));
   VkDescriptorSetLayoutBinding lb[MAX_BINDINGS];
   VkDescriptorPoolSize ps[MAX_BINDINGS];
   for (uint32_t i = 0; i < n_bindings; i++) {
      lb[i] = (VkDescriptorSetLayoutBinding){.binding = bindings[i].binding,
         .descriptorType = bindings[i].type, .descriptorCount = bindings[i].count,
         .stageFlags = stage};
      ps[i] = (VkDescriptorPoolSize){bindings[i].type, bindings[i].count};
   }
   VkDescriptorSetLayoutCreateInfo dsli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = n_bindings, .pBindings = lb};
   VkDescriptorSetLayout dsl[4];
   for (uint32_t s = 0; s <= want_set; s++) {
      VkDescriptorSetLayoutCreateInfo empty = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
      CHECK(vkCreateDescriptorSetLayout(device, s == want_set ? &dsli : &empty, NULL, &dsl[s]));
   }
   VkPushConstantRange pcr = {stage, 0, push_size};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = want_set + 1, .pSetLayouts = dsl,
      .pushConstantRangeCount = push_size ? 1 : 0, .pPushConstantRanges = &pcr};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkDescriptorSet set = VK_NULL_HANDLE;
   if (n_bindings) {
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .maxSets = 1, .poolSizeCount = n_bindings, .pPoolSizes = ps};
      VkDescriptorPool pool;
      CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
      VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl[want_set]};
      CHECK(vkAllocateDescriptorSets(device, &dsai, &set));
   }

   VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
   VkCommandPool cp;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &cp));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 3};
   VkCommandBuffer cmds[3];
   CHECK(vkAllocateCommandBuffers(device, &cbai, cmds));
   VkCommandBufferBeginInfo cbbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};

   /* Setup commands: upload every sampled image, move the targets to GENERAL. */
   CHECK(vkBeginCommandBuffer(cmds[0], &cbbi));
   for (uint32_t i = 0; i < n_rt; i++) {
      VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
         .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
         .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
         .image = rt[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      vkCmdPipelineBarrier(cmds[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1, &b);
   }
   for (uint32_t i = 0; i < n_bindings; i++) {
      struct binding *b = &bindings[i];
      VkDescriptorImageInfo dii[16];
      VkDescriptorBufferInfo dbi[16];
      if (b->count > 16) { fprintf(stderr, "binding %u: array too long\n", b->binding); return 1; }
      for (uint32_t e = 0; e < b->count; e++) {
         dii[e] = (VkDescriptorImageInfo){.sampler = sampler};
         if (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
             b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            const char *v = env_b("FSRUN_TEX_FORMAT", b->binding);
            VkFormat f = v ? strtoul(v, NULL, 10) : VK_FORMAT_R16G16B16A16_SFLOAT;
            v = env_b("FSRUN_TEX_MODE", b->binding);
            uint32_t mode = v ? strtoul(v, NULL, 10) : 0;
            if (!bytes_per_texel(f)) { fprintf(stderr, "binding %u: format %d unsupported\n", b->binding, f); return 1; }
            VkImage image;
            /* A compute shader's storage images are its targets: they get the target size. */
            const int target = compute && b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            const uint32_t tw = target ? w : tex_w, th = target ? h : tex_h;
            IMAGE(image, dii[e].imageView, f, tw, th,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                      ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0));
            if (target && !out_image) { out_image = image; out_format = f; }
            BUFFER(staging, texels, (VkDeviceSize)tw * th * bytes_per_texel(f), VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            fill(texels, f, tw, th, b->binding + e, mode);
            VkImageMemoryBarrier to_dst = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            vkCmdPipelineBarrier(cmds[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &to_dst);
            VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
               .imageExtent = {tw, th, 1}};
            vkCmdCopyBufferToImage(cmds[0], staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            VkImageMemoryBarrier to_read = to_dst;
            to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_read.newLayout = b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                   ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmds[0], VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 shader_stage, 0, 0, NULL, 0, NULL, 1, &to_read);
            dii[e].imageLayout = to_read.newLayout;
         } else if (b->type != VK_DESCRIPTOR_TYPE_SAMPLER) {
            size_t file_size = 0;
            const char *path = env_b("FSRUN_UBO", b->binding);
            uint8_t *data = path ? read_file(path, &file_size) : NULL;
            VkDeviceSize size = b->size > file_size ? b->size : file_size;
            if (size < 256) size = 256;
            BUFFER(buffer, mapped, size, b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                      ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            memset(mapped, 0, size);
            if (data) memcpy(mapped, data, file_size);
            dbi[e] = (VkDescriptorBufferInfo){buffer, 0, VK_WHOLE_SIZE};
         }
      }
      VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
         .dstBinding = b->binding, .descriptorCount = b->count, .descriptorType = b->type,
         .pImageInfo = dii, .pBufferInfo = dbi};
      vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);
   }
   CHECK(vkEndCommandBuffer(cmds[0]));

   /* Pipeline. */
   VkShaderModuleCreateInfo vmi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof(ird_vert_spv), .pCode = ird_vert_spv};
   if (getenv("FSRUN_VS")) {
      size_t vs_size;
      vmi.pCode = read_file(getenv("FSRUN_VS"), &vs_size);
      vmi.codeSize = vs_size;
   }
   VkShaderModuleCreateInfo fmi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = spv_size, .pCode = spv};
   VkShaderModule vs = VK_NULL_HANDLE, fs;
   if (!compute)
      CHECK(vkCreateShaderModule(device, &vmi, NULL, &vs));
   CHECK(vkCreateShaderModule(device, &fmi, NULL, &fs));
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = entry}};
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
   VkPipelineColorBlendAttachmentState cba[MAX_RT];
   for (uint32_t i = 0; i < n_rt; i++)
      cba[i] = (VkPipelineColorBlendAttachmentState){.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cbs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = n_rt, .pAttachments = cba};
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vis,
      .pInputAssemblyState = &ias, .pViewportState = &vps, .pRasterizationState = &rs,
      .pMultisampleState = &ms, .pColorBlendState = &cbs, .pDynamicState = &ds,
      .layout = layout, .renderPass = rp};
   VkComputePipelineCreateInfo cpci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = fs, .pName = entry},
      .layout = layout};
   VkPipeline pipeline;
   if (compute)
      CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpci, NULL, &pipeline));
   else
      CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipeline));

   /* Frame commands. */
   uint8_t push[256] = {0};
   if (getenv("FSRUN_PUSH")) {
      size_t size;
      uint8_t *data = read_file(getenv("FSRUN_PUSH"), &size);
      memcpy(push, data, size < sizeof(push) ? size : sizeof(push));
   }
   VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
   VkRect2D sc = {{0, 0}, {w, h}};
   CHECK(vkBeginCommandBuffer(cmds[1], &cbbi));
   for (uint32_t p = 0; p < passes && compute; p++) {
      vkCmdBindPipeline(cmds[1], bind_point, pipeline);
      if (n_bindings)
         vkCmdBindDescriptorSets(cmds[1], bind_point, layout, want_set, 1, &set, 0, NULL);
      if (push_size)
         vkCmdPushConstants(cmds[1], layout, stage, 0, push_size, push);
      vkCmdDispatch(cmds[1], (w + local[0] - 1) / local[0], (h + local[1] - 1) / local[1], 1);
   }
   for (uint32_t p = 0; p < passes && !compute; p++) {
      VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = rp, .framebuffer = fb, .renderArea = sc};
      vkCmdBeginRenderPass(cmds[1], &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmds[1], VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      if (n_bindings)
         vkCmdBindDescriptorSets(cmds[1], VK_PIPELINE_BIND_POINT_GRAPHICS, layout, want_set, 1, &set, 0, NULL);
      vkCmdSetViewport(cmds[1], 0, 1, &vp);
      vkCmdSetScissor(cmds[1], 0, 1, &sc);
      if (push_size)
         vkCmdPushConstants(cmds[1], layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, push_size, push);
      vkCmdDraw(cmds[1], 3, 1, 0, 0);
      vkCmdEndRenderPass(cmds[1]);
   }
   CHECK(vkEndCommandBuffer(cmds[1]));

   /* Readback of target 0. */
   const VkDeviceSize rt_bytes = out_image ? (VkDeviceSize)w * h * bytes_per_texel(out_format) : 0;
   BUFFER(readback, pixels, rt_bytes ? rt_bytes : 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   CHECK(vkBeginCommandBuffer(cmds[2], &cbbi));
   if (rt_bytes) {
      VkMemoryBarrier to_copy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = compute ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
      vkCmdPipelineBarrier(cmds[2], compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                            : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &to_copy, 0, NULL, 0, NULL);
      VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {w, h, 1}};
      vkCmdCopyImageToBuffer(cmds[2], out_image, VK_IMAGE_LAYOUT_GENERAL, readback, 1, &region);
      VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmds[2], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &to_host, 0, NULL, 0, NULL);
   }
   CHECK(vkEndCommandBuffer(cmds[2]));

   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fci, NULL, &fence));
   double *times = calloc(frames, sizeof(*times));
   for (uint32_t f = 0; f < frames + 2; f++) {
      /* f == 0: setup; 1..frames: the shader; frames + 1: readback. */
      VkCommandBuffer cmd = cmds[f == 0 ? 0 : f <= frames ? 1 : 2];
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
         .pCommandBuffers = &cmd};
      struct timespec t0, t1;
      clock_gettime(CLOCK_MONOTONIC, &t0);
      CHECK(vkQueueSubmit(queue, 1, &si, fence));
      CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(60000000000)));
      clock_gettime(CLOCK_MONOTONIC, &t1);
      CHECK(vkResetFences(device, 1, &fence));
      if (f >= 1 && f <= frames)
         times[f - 1] = (double)(t1.tv_sec - t0.tv_sec) * 1e6 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e3;
   }
   /* Under libtrace_ioctl.so: dump the driver's mappings now that the pipeline has been used. */
   void (*trace_snapshot)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "mali_g2_trace_snapshot");
   if (trace_snapshot)
      trace_snapshot();
   double first = times[0];
   qsort(times, frames, sizeof(*times), compare_double);
   uint64_t hash = UINT64_C(0xcbf29ce484222325);
   for (VkDeviceSize i = 0; i < rt_bytes; i++)
      hash = (hash ^ pixels[i]) * UINT64_C(0x100000001b3);
   if (getenv("FSRUN_DUMP") && rt_bytes) {
      FILE *out = fopen(getenv("FSRUN_DUMP"), "wb");
      if (!out || fwrite(pixels, 1, rt_bytes, out) != rt_bytes) { perror("FSRUN_DUMP"); return 1; }
      fclose(out);
   }
   printf("FSRUN_RESULT dev=%s entry=%s %ux%u rt=%u bindings=%u push=%u frames=%u passes=%u "
          "first_us=%.0f frame_us=%.0f min_us=%.0f hash=%016llx\n", props.deviceName, entry, w, h,
          compute ? 0 : n_rt, n_bindings, push_size, frames, passes, first, times[frames / 2], times[0],
          (unsigned long long)hash);
   return 0;
}
