/* Times any compute shader on made-up inputs that are the same for every driver: compare our driver
 * with the vendor's, or one switch with another, on the shaders of a real application.
 *
 * usage: vulkan_csbench <driver.so> <file.spv>[:x,y,z]...
 *   Every descriptor gets its own resource: buffers of 4 MiB whose words follow the types in the
 *   module (floats around 0.5, integers 1 to 3, matrices the identity), 1280x736 images (3D 64^3,
 *   cubes 128) with a smooth picture and some noise. Push constants are filled like buffers.
 *   Without x,y,z the size follows the local size, to cover about 1280x736 threads.
 *   Prints the best and the median time of one dispatch in us.
 *   CSB_R=0 only compiles (on the fake kernel of tools/fakekbase, too).
 *   CSB_RECORD_ONLY=1 records a command buffer without submitting it. Fixed
 *   descriptor arrays share one resource per binding in this mode only.
 *   CSB_ROBUST=1 enables robustBufferAccess to match captures using that feature.
 *   CSB_STATS=1 prints the final pipeline's KHR executable statistics.
 *   CSB_CACHE=<dir> writes each pipeline cache there, for tools/analysis/mbs.py.
 *   CSB_N=<dispatches per submit, 6>  CSB_R=<submits, 8>
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d (line %d)\n", #call, r_, __LINE__); return 1; } } while (0)
#define BUF_BYTES (4u << 20)
#define STAGING_BYTES (32u << 20)
#define MAX_RES 48
#define MAX_SETS 4
#define W 1280
#define H 736

static PFN_vkGetInstanceProcAddr get;
static VkInstance instance;
static VkDevice dev;
static VkPhysicalDeviceMemoryProperties mp;
#define F(name) ((PFN_##name)get(instance, #name))

static int
print_stats(VkPipeline pipeline)
{
   VkPipelineInfoKHR info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, .pipeline = pipeline};
   uint32_t count = 0;
   CHECK(F(vkGetPipelineExecutablePropertiesKHR)(dev, &info, &count, NULL));
   if (!count) {
      fprintf(stderr, "No pipeline executables\n");
      return 1;
   }

   for (uint32_t i = 0; i < count; i++) {
      VkPipelineExecutableInfoKHR exec = {.sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR,
                                          .pipeline = pipeline, .executableIndex = i};
      uint32_t n = 0;
      CHECK(F(vkGetPipelineExecutableStatisticsKHR)(dev, &exec, &n, NULL));
      if (!n) {
         fprintf(stderr, "No statistics for executable %u\n", i);
         return 1;
      }
      VkPipelineExecutableStatisticKHR *stats = calloc(n, sizeof(*stats));
      if (!stats)
         return 1;
      for (uint32_t j = 0; j < n; j++)
         stats[j].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR;
      VkResult result = F(vkGetPipelineExecutableStatisticsKHR)(dev, &exec, &n, stats);
      if (result != VK_SUCCESS) {
         free(stats);
         fprintf(stderr, "Reading pipeline statistics failed: %d\n", result);
         return 1;
      }
      for (uint32_t j = 0; j < n; j++) {
         VkPipelineExecutableStatisticKHR *s = &stats[j];
         printf("STAT\t%u\t%s\t%u\t", i, s->name, s->format);
         switch (s->format) {
         case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_BOOL32_KHR: printf("%u\n", s->value.b32); break;
         case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_INT64_KHR: printf("%" PRId64 "\n", s->value.i64); break;
         case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_UINT64_KHR: printf("%" PRIu64 "\n", s->value.u64); break;
         case VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR: printf("%.17g\n", s->value.f64); break;
         default:
            free(stats);
            fprintf(stderr, "Unknown pipeline statistic format\n");
            return 1;
         }
      }
      free(stats);
   }
   return 0;
}

/* ---- the module ---- */
struct id {
   uint16_t op;
   uint32_t a, b, c;   /* operands after the result id */
   uint32_t set, binding, stride, spec, value;
   uint32_t words;     /* offset of the instruction */
   bool has, ssbo;
};
static uint32_t code[1 << 20];
static size_t code_words;
static struct id *ids;

static uint32_t
member(uint32_t type, uint32_t m, uint32_t what)
{
   for (size_t i = 5; i < code_words && code[i] >> 16; i += code[i] >> 16)
      if ((code[i] & 0xffff) == 72 && code[i + 1] == type && code[i + 2] == m && code[i + 3] == what)
         return code[i + 4];
   return 0;
}

static uint32_t seed;
static uint32_t rnd(void) { seed = seed * 1664525u + 1013904223u; return seed >> 8; }

static void
put(uint8_t *out, uint32_t off, uint32_t end, uint32_t v)
{
   if (off + 4 <= end)
      memcpy(out + off, &v, 4);
}

/* Fills one value of a type at an offset, returns the bytes it takes. */
static uint32_t
fill(uint32_t type, uint8_t *out, uint32_t off, uint32_t end, uint32_t mstride)
{
   const struct id *t = &ids[type];
   float f;
   uint32_t v, n = 0;
   switch (t->op) {
   case 22: /* float */
      f = 0.35f + (rnd() & 255) / 850.0f;
      memcpy(&v, &f, 4);
      put(out, off, end, v);
      return 4;
   case 20: case 21: /* bool, int */
      put(out, off, end, 1 + rnd() % 3);
      return 4;
   case 23: /* vector */
      for (uint32_t i = 0; i < t->b; i++)
         n += fill(t->a, out, off + n, end, 0);
      return n;
   case 24: /* matrix */
      for (uint32_t c = 0; c < t->b; c++)
         for (uint32_t r = 0; r < 4; r++) {
            f = c == r ? 1.0f : 0.0f;
            memcpy(&v, &f, 4);
            put(out, off + c * (mstride ? mstride : 16) + r * 4, end, v);
         }
      return t->b * (mstride ? mstride : 16);
   case 28: { /* array */
      const uint32_t len = ids[t->b].value, stride = t->stride ? t->stride : 4;
      for (uint32_t i = 0; i < len && i < 256 && off + i * stride < end; i++)
         fill(t->a, out, off + i * stride, end, mstride);
      return len * stride;
   }
   case 29: { /* runtime array */
      const uint32_t stride = t->stride ? t->stride : 4;
      const uint32_t first = off;
      for (uint32_t i = 0; i < 64 && off + stride <= end; i++, off += stride)
         fill(t->a, out, off, end, mstride);
      while (off < end) { /* the first 64 again and again */
         const uint32_t n = off - first < end - off ? off - first : end - off;
         memcpy(out + off, out + first, n);
         off += n;
      }
      return end - first;
   }
   case 30: { /* struct */
      const uint32_t count = (code[t->words] >> 16) - 2;
      for (uint32_t m = 0; m < count; m++) {
         const uint32_t o = member(type, m, 35);
         const uint32_t s = fill(code[t->words + 2 + m], out, off + o, end, member(type, m, 7));
         n = o + s > n ? o + s : n;
      }
      return n;
   }
   default:
      put(out, off, end, 0);
      return 8;
   }
}

static VkFormat
image_format(uint32_t f)
{
   switch (f) {
   case 1: return VK_FORMAT_R32G32B32A32_SFLOAT;
   case 2: return VK_FORMAT_R16G16B16A16_SFLOAT;
   case 3: return VK_FORMAT_R32_SFLOAT;
   case 4: return VK_FORMAT_R8G8B8A8_UNORM;
   case 5: return VK_FORMAT_R8G8B8A8_SNORM;
   case 6: return VK_FORMAT_R32G32_SFLOAT;
   case 7: return VK_FORMAT_R16G16_SFLOAT;
   case 8: return VK_FORMAT_B10G11R11_UFLOAT_PACK32;
   case 9: return VK_FORMAT_R16_SFLOAT;
   case 15: return VK_FORMAT_R8_UNORM;
   case 16: return VK_FORMAT_R16G16_SNORM;
   case 21: return VK_FORMAT_R32G32B32A32_SINT;
   case 24: return VK_FORMAT_R32_SINT;
   case 30: return VK_FORMAT_R32G32B32A32_UINT;
   case 33: return VK_FORMAT_R32_UINT;
   case 35: return VK_FORMAT_R32G32_UINT;
   default: return VK_FORMAT_R16G16B16A16_SFLOAT;
   }
}

static uint16_t
half(float f)
{
   uint32_t u;
   memcpy(&u, &f, 4);
   const int e = (int)(u >> 23 & 255) - 112;
   return e <= 0 ? 0 : (u >> 16 & 0x8000) | e << 10 | (u >> 13 & 1023);
}

static uint32_t
memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t i = 0; i < mp.memoryTypeCount; i++)
      if ((bits >> i & 1) && (mp.memoryTypes[i].propertyFlags & want) == want)
         return i;
   return 0;
}

struct res {
   uint32_t set, binding, count;
   VkDescriptorType type;
   uint32_t ptr_type;
   VkBuffer buf;
   VkImage img;
   VkImageView view;
   VkDeviceMemory mem;
   uint32_t w, h, d, layers;
};

static int
cmp(const void *a, const void *b)
{
   const double x = *(const double *)a, y = *(const double *)b;
   return x < y ? -1 : x > y;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 3)
      return 2;
   const uint32_t N = getenv("CSB_N") ? atoi(getenv("CSB_N")) : 6;
   uint32_t R = getenv("CSB_R") ? atoi(getenv("CSB_R")) : 8;
   const bool record = getenv("CSB_RECORD_ONLY") && atoi(getenv("CSB_RECORD_ONLY"));
   if (record) R = 1;
   const bool robust = getenv("CSB_ROBUST") && atoi(getenv("CSB_ROBUST"));
   const bool stats = getenv("CSB_STATS") && atoi(getenv("CSB_STATS"));
   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkCreateInstance create = NULL;
   get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
   if (!get) {
      hwvulkan_device_t *hal = NULL;
      hwvulkan_module_t *module = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      if (!module || module->common.methods->open(&module->common, HWVULKAN_DEVICE_0, (hw_device_t **)&hal))
         return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create)
      create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   const VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .apiVersion = VK_API_VERSION_1_3};
   CHECK(create(&(VkInstanceCreateInfo){.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
                                        .pApplicationInfo = &app}, NULL, &instance));
   uint32_t one = 1;
   VkPhysicalDevice phys;
   F(vkEnumeratePhysicalDevices)(instance, &one, &phys);
   VkPhysicalDeviceProperties props;
   F(vkGetPhysicalDeviceProperties)(phys, &props);
   VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR executable = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR};
   const char *ext[2];
   uint32_t num_ext = 0;
   if (stats) ext[num_ext++] = VK_KHR_PIPELINE_EXECUTABLE_PROPERTIES_EXTENSION_NAME;
   VkPhysicalDeviceMutableDescriptorTypeFeaturesEXT mutable_type = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MUTABLE_DESCRIPTOR_TYPE_FEATURES_EXT,
      .pNext = stats ? &executable : NULL};
   VkPhysicalDeviceVulkan13Features have13 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES,
                                             .pNext = &mutable_type};
   VkPhysicalDeviceVulkan12Features have12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES, .pNext = &have13};
   VkPhysicalDeviceVulkan11Features have11 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES, .pNext = &have12};
   VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have11};
   F(vkGetPhysicalDeviceFeatures2)(phys, &have);
   if (robust && !have.features.robustBufferAccess) {
      fprintf(stderr, "CSB_ROBUST requires robustBufferAccess\n");
      return 1;
   }
   if (stats && !executable.pipelineExecutableInfo) {
      fprintf(stderr, "CSB_STATS requires pipelineExecutableInfo\n");
      return 1;
   }
   if (mutable_type.mutableDescriptorType) ext[num_ext++] = VK_EXT_MUTABLE_DESCRIPTOR_TYPE_EXTENSION_NAME;
   have.features.robustBufferAccess = robust;
   have11.protectedMemory = false;
   have13.robustImageAccess = false;
   const float prio = 1;
   CHECK(F(vkCreateDevice)(phys, &(VkDeviceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &have, .queueCreateInfoCount = 1,
      .enabledExtensionCount = num_ext, .ppEnabledExtensionNames = ext,
      .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                      .queueCount = 1, .pQueuePriorities = &prio}}, NULL, &dev));
   VkQueue queue;
   F(vkGetDeviceQueue)(dev, 0, 0, &queue);
   F(vkGetPhysicalDeviceMemoryProperties)(phys, &mp);
   VkCommandPool pool;
   CHECK(F(vkCreateCommandPool)(dev, &(VkCommandPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT}, NULL, &pool));
   VkCommandBuffer cmd;
   CHECK(F(vkAllocateCommandBuffers)(dev, &(VkCommandBufferAllocateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1}, &cmd));
   VkQueryPool qp;
   CHECK(F(vkCreateQueryPool)(dev, &(VkQueryPoolCreateInfo){.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2}, NULL, &qp));
   VkSampler smp;
   CHECK(F(vkCreateSampler)(dev, &(VkSamplerCreateInfo){.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR, .maxLod = VK_LOD_CLAMP_NONE,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE}, NULL, &smp));
   VkBuffer sbuf;
   VkDeviceMemory smem;
   uint8_t *smap;
   CHECK(F(vkCreateBuffer)(dev, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = STAGING_BYTES, .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT}, NULL, &sbuf));
   VkMemoryRequirements mr;
   F(vkGetBufferMemoryRequirements)(dev, sbuf, &mr);
   CHECK(F(vkAllocateMemory)(dev, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = mr.size, .memoryTypeIndex = memory_type(mr.memoryTypeBits,
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)}, NULL, &smem));
   CHECK(F(vkBindBufferMemory)(dev, sbuf, smem, 0));
   CHECK(F(vkMapMemory)(dev, smem, 0, VK_WHOLE_SIZE, 0, (void **)&smap));

   for (int a = 2; a < argc; a++) {
      char path[512];
      uint32_t gx = 0, gy = 1, gz = 1;
      snprintf(path, sizeof(path), "%s", argv[a]);
      char *colon = strrchr(path, ':');
      if (colon) { *colon = 0; sscanf(colon + 1, "%u,%u,%u", &gx, &gy, &gz); }
      const char *name = strrchr(path, '/') ? strrchr(path, '/') + 1 : path;
      FILE *f = fopen(path, "rb");
      if (!f) { fprintf(stderr, "no %s\n", path); return 1; }
      code_words = fread(code, 4, 1 << 20, f);
      fclose(f);
      ids = calloc(code[3], sizeof(*ids));
      uint32_t ls[3] = {1, 1, 1}, push_type = 0, nr = 0;
      struct res res[MAX_RES] = {0};
      const char *entry = "main";
      for (size_t i = 5; i < code_words && code[i] >> 16; i += code[i] >> 16) {
         const uint32_t *w = &code[i], op = w[0] & 0xffff, n = w[0] >> 16;
         if (op == 15) entry = (const char *)&w[3];
         if (op == 16 && w[2] == 17) memcpy(ls, &w[3], 12);
         if (op == 71) {
            if (w[2] == 33) { ids[w[1]].binding = w[3]; ids[w[1]].has = true; }
            if (w[2] == 34) ids[w[1]].set = w[3];
            if (w[2] == 3) ids[w[1]].ssbo = true;
            if (w[2] == 6) ids[w[1]].stride = w[3];
         }
         if (op >= 19 && op <= 32) {
            struct id *t = &ids[w[1]];
            t->op = op; t->words = i;
            t->a = n > 2 ? w[2] : 0; t->b = n > 3 ? w[3] : 0;
         }
         if (op == 43) ids[w[2]].value = w[3];
         if (op == 59 && w[3] == 9) push_type = ids[w[1]].b;
         if (op == 59 && ids[w[2]].has && nr < MAX_RES) {
            struct res *r = &res[nr++];
            uint32_t t = ids[w[1]].b;
            r->set = ids[w[2]].set; r->binding = ids[w[2]].binding; r->ptr_type = t;
            const struct id *ty = &ids[t];
            r->count = 1;
            /* compile only: the bindless heaps of vkd3d-proton, unsized arrays of one mutable binding */
            const bool heap = !R && ty->op == 29;
            if (heap) {
               r->count = 4096;
               r->ptr_type = ty->a;
               ty = &ids[ty->a];
            } else if ((!R || record) && ty->op == 28 && ids[ty->b].value) {
               r->count = ids[ty->b].value;
               r->ptr_type = ty->a;
               ty = &ids[ty->a];
            }
            if (ty->op == 26) r->type = VK_DESCRIPTOR_TYPE_SAMPLER;
            else if (!R && ty->op == 27 && ids[ty->a].op == 25 && ids[ty->a].b <= 3)
               r->type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            else if (ty->op == 25)
               r->type = code[ty->words + 7] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            else if (ty->op == 30)
               r->type = w[3] == 12 || ty->ssbo ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            else r->type = VK_DESCRIPTOR_TYPE_MAX_ENUM;
            if (heap && r->type != VK_DESCRIPTOR_TYPE_MAX_ENUM) {
               if (mutable_type.mutableDescriptorType) r->type = VK_DESCRIPTOR_TYPE_MUTABLE_EXT;
               for (uint32_t k = 0; k + 1 < nr; k++)
                  if (res[k].set == r->set && res[k].binding == r->binding) { nr--; break; }
            }
         }
      }
      bool skip = false;
      uint32_t descriptors = 0;
      for (uint32_t i = 0; i < nr; i++) {
         skip |= res[i].type == VK_DESCRIPTOR_TYPE_MAX_ENUM || res[i].set >= MAX_SETS;
         if (record) {
            if (res[i].count > MAX_RES - descriptors) { skip = true; break; }
            descriptors += res[i].count;
         }
      }
      if (skip) { printf("%-52s skipped\n", name); free(ids); continue; }
      if (!gx) {
         if (ls[1] > 1) { gx = W / ls[0]; gy = H / ls[1]; gz = 1; }
         else gx = ls[0] >= 256 ? 512 : 4096;
      }

      VkDescriptorSetLayout sl[MAX_SETS];
      for (uint32_t s = 0; s < MAX_SETS; s++) {
         static const VkDescriptorType any[] = {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER,
            VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
         VkMutableDescriptorTypeListEXT lists[MAX_RES];
         VkDescriptorSetLayoutBinding lb[MAX_RES];
         uint32_t c = 0;
         for (uint32_t i = 0; i < MAX_RES; i++) lists[i] = (VkMutableDescriptorTypeListEXT){6, any};
         for (uint32_t i = 0; i < nr; i++)
            if (res[i].set == s)
               lb[c++] = (VkDescriptorSetLayoutBinding){.binding = res[i].binding, .descriptorType = res[i].type,
                  .descriptorCount = res[i].count, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
         CHECK(F(vkCreateDescriptorSetLayout)(dev, &(VkDescriptorSetLayoutCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .pNext = mutable_type.mutableDescriptorType ? &(VkMutableDescriptorTypeCreateInfoEXT){
               .sType = VK_STRUCTURE_TYPE_MUTABLE_DESCRIPTOR_TYPE_CREATE_INFO_EXT,
               .mutableDescriptorTypeListCount = c, .pMutableDescriptorTypeLists = lists} : NULL,
            .bindingCount = c, .pBindings = lb}, NULL, &sl[s]));
      }
      uint32_t push[32] = {0};
      seed = 7;
      if (R && push_type) fill(push_type, (uint8_t *)push, 0, sizeof(push), 0);
      VkPipelineLayout pl;
      CHECK(F(vkCreatePipelineLayout)(dev, &(VkPipelineLayoutCreateInfo){
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = MAX_SETS, .pSetLayouts = sl,
         .pushConstantRangeCount = 1,
         .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push)}}, NULL, &pl));
      VkDescriptorPool dp = VK_NULL_HANDLE;
      VkDescriptorSet ds[MAX_SETS];
      if (R) {
         const VkDescriptorPoolSize ps[] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_RES}, {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_RES},
            {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, MAX_RES}, {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, MAX_RES}, {VK_DESCRIPTOR_TYPE_SAMPLER, MAX_RES}};
         CHECK(F(vkCreateDescriptorPool)(dev, &(VkDescriptorPoolCreateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = MAX_SETS, .poolSizeCount = 5,
            .pPoolSizes = ps}, NULL, &dp));
         CHECK(F(vkAllocateDescriptorSets)(dev, &(VkDescriptorSetAllocateInfo){
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = MAX_SETS,
            .pSetLayouts = sl}, ds));
      }

      for (uint32_t i = 0; R && i < nr; i++) {
         struct res *r = &res[i];
         VkWriteDescriptorSet wr = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds[r->set],
            .dstBinding = r->binding, .descriptorCount = 1, .descriptorType = r->type};
         VkDescriptorBufferInfo bi;
         VkDescriptorImageInfo ii = {.sampler = smp, .imageLayout = VK_IMAGE_LAYOUT_GENERAL};
         if (!record) {
            CHECK(F(vkBeginCommandBuffer)(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
         }
         seed = r->binding * 977 + 13;
         if (r->type == VK_DESCRIPTOR_TYPE_SAMPLER) {
         } else if (r->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || r->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER) {
            CHECK(F(vkCreateBuffer)(dev, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BUF_BYTES,
               .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT}, NULL, &r->buf));
            F(vkGetBufferMemoryRequirements)(dev, r->buf, &mr);
            CHECK(F(vkAllocateMemory)(dev, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
               .memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)}, NULL, &r->mem));
            CHECK(F(vkBindBufferMemory)(dev, r->buf, r->mem, 0));
            if (!record) {
               memset(smap, 0, BUF_BYTES);
               fill(r->ptr_type, smap, 0, BUF_BYTES, 0);
               F(vkCmdCopyBuffer)(cmd, sbuf, r->buf, 1, &(VkBufferCopy){0, 0, BUF_BYTES});
            }
            bi = (VkDescriptorBufferInfo){r->buf, 0, r->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ? 65536 : BUF_BYTES};
            wr.pBufferInfo = &bi;
         } else {
            const uint32_t *t = &code[ids[r->ptr_type].words];
            const uint32_t dim = t[3], arrayed = t[5], sampled = ids[t[2]].op;
            const bool storage = r->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            VkFormat fmt = storage ? image_format(t[8]) : sampled == 21 ? VK_FORMAT_R32_UINT : VK_FORMAT_R16G16B16A16_SFLOAT;
            if (storage && t[8] == 0 && sampled == 21) fmt = VK_FORMAT_R32_UINT;
            r->w = dim == 2 ? 64 : dim == 3 ? 128 : W; r->h = dim == 2 ? 64 : dim == 3 ? 128 : H;
            r->d = dim == 2 ? 64 : 1; r->layers = dim == 3 ? 6 : arrayed ? 4 : 1;
            CHECK(F(vkCreateImage)(dev, &(VkImageCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
               .flags = dim == 3 ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0,
               .imageType = dim == 2 ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, .format = fmt, .extent = {r->w, r->h, r->d},
               .mipLevels = 1, .arrayLayers = r->layers, .samples = 1,
               .usage = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT}, NULL, &r->img));
            F(vkGetImageMemoryRequirements)(dev, r->img, &mr);
            CHECK(F(vkAllocateMemory)(dev, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
               .memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)}, NULL, &r->mem));
            CHECK(F(vkBindImageMemory)(dev, r->img, r->mem, 0));
            CHECK(F(vkCreateImageView)(dev, &(VkImageViewCreateInfo){.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = r->img,
               .viewType = dim == 2 ? VK_IMAGE_VIEW_TYPE_3D : dim == 3 ? VK_IMAGE_VIEW_TYPE_CUBE : arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D,
               .format = fmt, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, r->layers}}, NULL, &r->view));
            if (!record) {
               F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0, NULL, 1,
                  &(VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                  .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = r->img, .srcQueueFamilyIndex = ~0u, .dstQueueFamilyIndex = ~0u,
                  .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, r->layers}});
               const uint32_t n = r->w * r->h * r->d * r->layers;
               if (!storage) {
                  for (uint32_t p = 0; p < n; p++) {
                     const float x = (p % r->w) / (float)r->w, y = (p / r->w % r->h) / (float)r->h;
                     if (sampled == 21) ((uint32_t *)smap)[p] = 1 + (p / 64 + rnd() % 3) % 7;
                     else for (int c = 0; c < 4; c++)
                        ((uint16_t *)smap)[p * 4 + c] = half(0.1f + 0.35f * (c & 1 ? x : y) + 0.3f * x * y + (rnd() & 255) / 2560.0f);
                  }
                  F(vkCmdCopyBufferToImage)(cmd, sbuf, r->img, VK_IMAGE_LAYOUT_GENERAL, 1, &(VkBufferImageCopy){
                     .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, r->layers}, .imageExtent = {r->w, r->h, r->d}});
               } else {
                  F(vkCmdClearColorImage)(cmd, r->img, VK_IMAGE_LAYOUT_GENERAL, &(VkClearColorValue){{0}}, 1,
                     &(VkImageSubresourceRange){VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, r->layers});
               }
            }
            ii.imageView = r->view;
            wr.pImageInfo = &ii;
         }
         if (r->type == VK_DESCRIPTOR_TYPE_SAMPLER) wr.pImageInfo = &ii;
         if (!record) {
            F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1,
               &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                  .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT}, 0, NULL, 0, NULL);
            CHECK(F(vkEndCommandBuffer)(cmd));
            CHECK(F(vkQueueSubmit)(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
               .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
            CHECK(F(vkQueueWaitIdle)(queue));
         }
         for (wr.dstArrayElement = 0; wr.dstArrayElement < r->count; wr.dstArrayElement++)
            F(vkUpdateDescriptorSets)(dev, 1, &wr, 0, NULL);
      }

      VkShaderModule sm;
      CHECK(F(vkCreateShaderModule)(dev, &(VkShaderModuleCreateInfo){
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = code_words * 4, .pCode = code}, NULL, &sm));
      VkPipeline p;
      VkPipelineCache cache = VK_NULL_HANDLE;
      const char *cache_dir = getenv("CSB_CACHE");
      if (cache_dir)
         CHECK(F(vkCreatePipelineCache)(dev, &(VkPipelineCacheCreateInfo){.sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO}, NULL, &cache));
      printf("%-52s ", name);
      CHECK(F(vkCreateComputePipelines)(dev, cache, 1, &(VkComputePipelineCreateInfo){
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
         .flags = stats ? VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR : 0,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = sm, .pName = entry}}, NULL, &p));
      if (cache_dir) {
         size_t size = 0;
         CHECK(F(vkGetPipelineCacheData)(dev, cache, &size, NULL));
         void *data = malloc(size);
         if (!data)
            return 1;
         CHECK(F(vkGetPipelineCacheData)(dev, cache, &size, data));
         char path[512];
         snprintf(path, sizeof(path), "%s/%s.cache", cache_dir, name);
         FILE *f = fopen(path, "wb");
         if (!f || fwrite(data, 1, size, f) != size) {
            fprintf(stderr, "Writing %s failed\n", path);
            return 1;
         }
         fclose(f);
         free(data);
         F(vkDestroyPipelineCache)(dev, cache, NULL);
      }
      if (stats) {
         printf("\n");
         if (print_stats(p))
            return 1;
      }
      double t[64];
      for (uint32_t r = 0; r < R && r < 64; r++) {
         CHECK(F(vkBeginCommandBuffer)(cmd, &(VkCommandBufferBeginInfo){.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
         if (!record) F(vkCmdResetQueryPool)(cmd, qp, 0, 2);
         F(vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
         F(vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, MAX_SETS, ds, 0, NULL);
         F(vkCmdPushConstants)(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
         const VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
         for (uint32_t k = 0; k <= N; k++) {
            if (!record && k == 1) F(vkCmdWriteTimestamp)(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp, 0);
            F(vkCmdDispatch)(cmd, gx, gy, gz);
            F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
         }
         if (!record) F(vkCmdWriteTimestamp)(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, qp, 1);
         CHECK(F(vkEndCommandBuffer)(cmd));
         if (record) break;
         CHECK(F(vkQueueSubmit)(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
         CHECK(F(vkQueueWaitIdle)(queue));
         uint64_t q[2];
         CHECK(F(vkGetQueryPoolResults)(dev, qp, 0, 2, sizeof(q), q, 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
         t[r] = (q[1] - q[0]) * (double)props.limits.timestampPeriod / 1e3 / N;
      }
      if (record) printf("recorded\n");
      else if (!R) printf("compiled\n");
      else {
         qsort(t, R, sizeof(*t), cmp);
         printf("%4u,%u,%u best %8.1f median %8.1f us\n", gx, gy, gz, t[0], t[R / 2]);
      }
      F(vkDestroyPipeline)(dev, p, NULL);
      F(vkDestroyShaderModule)(dev, sm, NULL);
      if (dp) F(vkDestroyDescriptorPool)(dev, dp, NULL);
      F(vkDestroyPipelineLayout)(dev, pl, NULL);
      for (uint32_t s = 0; s < MAX_SETS; s++) F(vkDestroyDescriptorSetLayout)(dev, sl[s], NULL);
      for (uint32_t i = 0; i < nr; i++) {
         if (res[i].view) F(vkDestroyImageView)(dev, res[i].view, NULL);
         if (res[i].img) F(vkDestroyImage)(dev, res[i].img, NULL);
         if (res[i].buf) F(vkDestroyBuffer)(dev, res[i].buf, NULL);
         if (res[i].mem) F(vkFreeMemory)(dev, res[i].mem, NULL);
      }
      free(ids);
   }
   return 0;
}
