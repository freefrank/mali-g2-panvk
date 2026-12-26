/* Runs a compute shader from any SPIR-V file that only uses buffers, on inputs that are the same for
 * every driver, and prints a hash of each buffer after it: compare our driver with the vendor's.
 *
 * usage: vulkan_csrun <driver.so> <groups> <max> <repeats> <file.spv>...
 *   Every binding gets a buffer of 4 MiB of words below max (max 0: all zero), made from its number;
 *   push constants are 1, 2, 3 and so on.
 *   The shaders run one after the other on their own buffers. With repeats > 1, runs that differ from
 *   the first are counted. CSRUN_DUMP=<directory> writes the buffers there.
 *   CSRUN_LOAD=<directory> fills binding b from <b>.bin, the rest of the buffer with zero.
 *   CSRUN_OFFSET<b> and CSRUN_RANGE<b> bind binding b at that byte offset and with that many bytes.
 *   CSRUN_ROBUST=1 asks for robustBufferAccess, 2 for robustBufferAccess2 as well.
 *   CSRUN_GRID_CHECK=1 runs the mixed command sequence for grid_reuse.comp.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WORDS (1024 * 1024)
#define MAX_BINDINGS 16
#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r_); return 1; } } while (0)

static PFN_vkGetInstanceProcAddr get;
static VkInstance instance;
#define F(name) ((PFN_##name)get(instance, #name))

static uint32_t
word(uint32_t binding, uint32_t i, uint32_t max)
{
   uint32_t x = (binding + 1) * 0x9e3779b9u ^ i * 0x85ebca6bu;
   x ^= x >> 15; x *= 0x2c1b3c6du; x ^= x >> 12; x *= 0x297a2d39u; x ^= x >> 15;
   return max ? x % max : 0;
}

/* The start of a buffer from a file; false if there is no file for this binding. */
static bool
load(uint32_t binding, uint32_t *out)
{
   const char *dir = getenv("CSRUN_LOAD");
   char path[512];
   snprintf(path, sizeof(path), "%s/%u.bin", dir ? dir : "", binding);
   FILE *f = dir ? fopen(path, "rb") : NULL;
   if (!f)
      return false;
   const size_t n = fread(out, 4, WORDS, f);
   memset(out + n, 0, (WORDS - n) * 4);
   fclose(f);
   return true;
}

/* Storage or uniform buffer of each binding of set 0; -1 for a shader with anything else. */
static int
reflect(const uint32_t *w, size_t n, VkDescriptorSetLayoutBinding *out)
{
   const uint32_t bound = w[3];
   struct { uint32_t type, binding, storage; uint8_t has, block, ssbo; } *id = calloc(bound, sizeof(*id));
   uint32_t count = 0;
   for (size_t i = 5; i < n && w[i] >> 16; i += w[i] >> 16) {
      const uint32_t op = w[i] & 0xffff;
      if (op == 71 && w[i + 2] == 33) { id[w[i + 1]].binding = w[i + 3]; id[w[i + 1]].has = 1; }
      if (op == 71 && w[i + 2] == 3) id[w[i + 1]].ssbo = 1;
      if (op == 32) { id[w[i + 1]].storage = w[i + 2]; id[w[i + 1]].type = w[i + 3]; }
      if (op == 59 && id[w[i + 2]].has) {
         const uint32_t ptr = w[i + 1];
         bool again = false; /* several blocks over one buffer */
         for (uint32_t k = 0; k < count; k++)
            again |= out[k].binding == id[w[i + 2]].binding;
         if (again)
            continue;
         if (count == MAX_BINDINGS || (id[ptr].storage != 2 && id[ptr].storage != 12))
            return -1;
         out[count++] = (VkDescriptorSetLayoutBinding){
            .binding = id[w[i + 2]].binding,
            .descriptorType = id[ptr].storage == 12 || id[id[ptr].type].ssbo
                                 ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
            .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
      }
   }
   free(id);
   return count;
}

static VkDeviceSize
option(const char *name, uint32_t binding, VkDeviceSize otherwise)
{
   char key[32];
   snprintf(key, sizeof(key), "%s%u", name, binding);
   return getenv(key) ? strtoull(getenv(key), NULL, 0) : otherwise;
}

static int
grid_sequence(VkCommandBuffer cmd, VkCommandBuffer secondary, VkPipelineLayout pl,
              VkDescriptorSet ds, VkPipeline p, VkPipeline wide, VkBuffer args,
              uint32_t *indirect)
{
   const VkDispatchIndirectCommand grids[] = {
      {4, 1, 1}, {4, 1, 1}, {5, 1, 1}, {5, 3, 1}, {5, 3, 2}, {5, 3, 2},
      {3, 4, 3}, {5, 3, 2}, {2, 2, 4}, {5, 3, 2}, {5, 3, 2}, {5, 3, 2},
      {5, 3, 2}, {5, 3, 2}, {5, 3, 2}, {4, 1, 1},
   };
   VkDeviceSize offset = 0;
   for (uint32_t i = 0; i < sizeof(grids) / sizeof(grids[0]); i++) {
      const VkCommandBuffer dst = i == 8 ? secondary : cmd;
      if (i == 8)
         CHECK(F(vkBeginCommandBuffer)(secondary, &(VkCommandBufferBeginInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
            .pInheritanceInfo = &(VkCommandBufferInheritanceInfo){
               .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO}}));
      if (i == 10)
         F(vkCmdFillBuffer)(cmd, args, 64, 65536, 0x12345678);
      if (i == 0 || i == 8 || i == 9 || i == 12 || i == 14) {
         F(vkCmdBindPipeline)(dst, VK_PIPELINE_BIND_POINT_COMPUTE, i == 8 || i == 12 ? wide : p);
         F(vkCmdBindDescriptorSets)(dst, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
      }
      if (i >= 5 && i <= 7) {
         /* Keep the same slot and pipeline for direct/indirect/indirect/direct. */
         F(vkCmdPipelineBarrier)(dst, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1,
            &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
               .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
               .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT},
            0, NULL, 0, NULL);
      } else {
         F(vkCmdPushConstants)(dst, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(i), &i);
      }
      if (i == 5 || i == 6 || (i >= 11 && i <= 13)) {
         memcpy((uint8_t *)indirect + offset, &grids[i], sizeof(grids[i]));
         F(vkCmdDispatchIndirect)(dst, args, offset);
         offset += sizeof(grids[i]);
      } else {
         F(vkCmdDispatch)(dst, grids[i].x, grids[i].y, grids[i].z);
      }
      if (i == 8) {
         CHECK(F(vkEndCommandBuffer)(secondary));
         F(vkCmdExecuteCommands)(cmd, 1, &secondary);
      }
   }
   return 0;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 6)
      return 2;
   const uint32_t groups = strtoul(argv[2], NULL, 0), max = strtoul(argv[3], NULL, 0);
   const uint32_t repeats = strtoul(argv[4], NULL, 0);
   const bool grid = getenv("CSRUN_GRID_CHECK") && atoi(getenv("CSRUN_GRID_CHECK"));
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
   VkPhysicalDeviceVulkan12Features have12 = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES};
   VkPhysicalDeviceFeatures2 have = {.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2, .pNext = &have12};
   F(vkGetPhysicalDeviceFeatures2)(phys, &have);
   have.features.robustBufferAccess = getenv("CSRUN_ROBUST") != NULL;
   const char *robustness2 = VK_EXT_ROBUSTNESS_2_EXTENSION_NAME;
   const bool robust2 = have.features.robustBufferAccess && atoi(getenv("CSRUN_ROBUST")) == 2;
   VkPhysicalDeviceRobustness2FeaturesEXT have_robust2 = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT, .robustBufferAccess2 = true};
   if (robust2)
      have12.pNext = &have_robust2;
   const float prio = 1;
   VkDevice dev;
   CHECK(F(vkCreateDevice)(phys, &(VkDeviceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &have, .queueCreateInfoCount = 1,
      .enabledExtensionCount = robust2, .ppEnabledExtensionNames = &robustness2,
      .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
                                                      .queueCount = 1, .pQueuePriorities = &prio}}, NULL, &dev));
   VkQueue queue;
   F(vkGetDeviceQueue)(dev, 0, 0, &queue);
   VkCommandPool pool;
   CHECK(F(vkCreateCommandPool)(dev, &(VkCommandPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT}, NULL, &pool));
   VkCommandBuffer cmd;
   CHECK(F(vkAllocateCommandBuffers)(dev, &(VkCommandBufferAllocateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool, .commandBufferCount = 1}, &cmd));
   VkCommandBuffer secondary = VK_NULL_HANDLE;
   if (grid)
      CHECK(F(vkAllocateCommandBuffers)(dev, &(VkCommandBufferAllocateInfo){
         .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
         .level = VK_COMMAND_BUFFER_LEVEL_SECONDARY, .commandBufferCount = 1}, &secondary));

   VkPhysicalDeviceMemoryProperties mp;
   F(vkGetPhysicalDeviceMemoryProperties)(phys, &mp);
   const VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   uint32_t type = 0;
   while (type < mp.memoryTypeCount && (mp.memoryTypes[type].propertyFlags & want) != want)
      type++;
   VkBuffer buf[MAX_BINDINGS];
   uint32_t *map;
   VkDeviceMemory mem;
   CHECK(F(vkAllocateMemory)(dev, &(VkMemoryAllocateInfo){.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = (VkDeviceSize)MAX_BINDINGS * WORDS * 4, .memoryTypeIndex = type}, NULL, &mem));
   CHECK(F(vkMapMemory)(dev, mem, 0, VK_WHOLE_SIZE, 0, (void **)&map));
   for (uint32_t b = 0; b < MAX_BINDINGS; b++) {
      CHECK(F(vkCreateBuffer)(dev, &(VkBufferCreateInfo){.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
         .size = WORDS * 4, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
            (grid && b == 1 ? VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT : 0)},
         NULL, &buf[b]));
      CHECK(F(vkBindBufferMemory)(dev, buf[b], mem, (VkDeviceSize)b * WORDS * 4));
   }

   uint32_t push[32];
   for (uint32_t i = 0; i < 32; i++)
      push[i] = i + 1;

   for (int a = 5; a < argc; a++) {
      const char *name = strrchr(argv[a], '/') ? strrchr(argv[a], '/') + 1 : argv[a];
      static uint32_t code[1 << 20];
      FILE *f = fopen(argv[a], "rb");
      if (!f) { fprintf(stderr, "no %s\n", argv[a]); return 1; }
      const size_t n = fread(code, 4, 1 << 20, f);
      fclose(f);
      VkDescriptorSetLayoutBinding lb[MAX_BINDINGS];
      const int count = reflect(code, n, lb);
      if (count < 0) { printf("%s: skipped\n", name); continue; }

      VkDescriptorSetLayout sl;
      CHECK(F(vkCreateDescriptorSetLayout)(dev, &(VkDescriptorSetLayoutCreateInfo){
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = count, .pBindings = lb},
         NULL, &sl));
      VkPipelineLayout pl;
      CHECK(F(vkCreatePipelineLayout)(dev, &(VkPipelineLayoutCreateInfo){
         .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &sl,
         .pushConstantRangeCount = 1,
         .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push)}}, NULL, &pl));
      VkDescriptorPool dp;
      const VkDescriptorPoolSize ps[2] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, MAX_BINDINGS},
                                          {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, MAX_BINDINGS}};
      CHECK(F(vkCreateDescriptorPool)(dev, &(VkDescriptorPoolCreateInfo){
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 2,
         .pPoolSizes = ps}, NULL, &dp));
      VkDescriptorSet ds;
      CHECK(F(vkAllocateDescriptorSets)(dev, &(VkDescriptorSetAllocateInfo){
         .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = dp, .descriptorSetCount = 1,
         .pSetLayouts = &sl}, &ds));
      for (int b = 0; b < count; b++) {
         const bool ubo = lb[b].descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
         F(vkUpdateDescriptorSets)(dev, 1, &(VkWriteDescriptorSet){
            .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = ds, .dstBinding = lb[b].binding,
            .descriptorCount = 1, .descriptorType = lb[b].descriptorType,
            .pBufferInfo = &(VkDescriptorBufferInfo){buf[b], option("CSRUN_OFFSET", lb[b].binding, 0),
               option("CSRUN_RANGE", lb[b].binding, ubo ? 65536 :
                      WORDS * 4 - option("CSRUN_OFFSET", lb[b].binding, 0))}}, 0, NULL);
      }
      VkShaderModule sm;
      CHECK(F(vkCreateShaderModule)(dev, &(VkShaderModuleCreateInfo){
         .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = n * 4, .pCode = code}, NULL, &sm));
      const char *entry = "main";
      for (size_t i = 5; i < n && code[i] >> 16; i += code[i] >> 16)
         if ((code[i] & 0xffff) == 15)
            entry = (const char *)&code[i + 3];
      VkPipeline p, wide = VK_NULL_HANDLE;
      VkComputePipelineCreateInfo ci = {
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = pl,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_COMPUTE_BIT,
                   .module = sm, .pName = entry}};
      CHECK(F(vkCreateComputePipelines)(dev, VK_NULL_HANDLE, 1, &ci, NULL, &p));
      if (grid) {
         if (count != 1 || lb[0].binding || max || getenv("CSRUN_LOAD"))
            return 2;
         const uint32_t width = 8;
         ci.stage.pSpecializationInfo = &(VkSpecializationInfo){
            .mapEntryCount = 1, .pMapEntries = &(VkSpecializationMapEntry){0, 0, sizeof(width)},
            .dataSize = sizeof(width), .pData = &width};
         CHECK(F(vkCreateComputePipelines)(dev, VK_NULL_HANDLE, 1, &ci, NULL, &wide));
      }

      uint64_t first[MAX_BINDINGS] = {0};
      uint32_t differ = 0;
      for (uint32_t r = 0; r < repeats; r++) {
         for (int b = 0; b < count; b++)
            for (uint32_t i = load(lb[b].binding, &map[b * WORDS]) ? WORDS : 0; i < WORDS; i++)
               map[b * WORDS + i] = word(lb[b].binding, i, max);
         CHECK(F(vkBeginCommandBuffer)(cmd, &(VkCommandBufferBeginInfo){
            .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
         if (grid) {
            if (grid_sequence(cmd, secondary, pl, ds, p, wide, buf[1], map + WORDS))
               return 1;
         } else {
            F(vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p);
            F(vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pl, 0, 1, &ds, 0, NULL);
            F(vkCmdPushConstants)(cmd, pl, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), push);
            F(vkCmdDispatch)(cmd, groups, 1, 1);
         }
         F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1,
            &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                               .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT},
            0, NULL, 0, NULL);
         CHECK(F(vkEndCommandBuffer)(cmd));
         CHECK(F(vkQueueSubmit)(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
            .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
         CHECK(F(vkQueueWaitIdle)(queue));

         bool same = true;
         for (int b = 0; b < count; b++) {
            uint64_t h = 0xcbf29ce484222325ull;
            for (uint32_t i = 0; i < WORDS; i++)
               h = (h ^ map[b * WORDS + i]) * 0x100000001b3ull;
            same &= r == 0 || h == first[b];
            if (r == 0)
               first[b] = h;
         }
         differ += !same;
         const char *dir = getenv("CSRUN_DUMP");
         if (dir && (r == 0 || !same)) {
            char path[512];
            snprintf(path, sizeof(path), "%s/%s.%s", dir, name, r ? "differ" : "out");
            f = fopen(path, "wb");
            if (f) { fwrite(map, 4, (size_t)count * WORDS, f); fclose(f); }
         }
      }
      printf("%s:", name);
      for (int b = 0; b < count; b++)
         printf(" %u=%08x", lb[b].binding, (uint32_t)(first[b] ^ first[b] >> 32));
      printf(" differ=%u\n", differ);
      F(vkDestroyPipeline)(dev, p, NULL);
      if (wide) F(vkDestroyPipeline)(dev, wide, NULL);
      F(vkDestroyShaderModule)(dev, sm, NULL);
      F(vkDestroyDescriptorPool)(dev, dp, NULL);
      F(vkDestroyPipelineLayout)(dev, pl, NULL);
      F(vkDestroyDescriptorSetLayout)(dev, sl, NULL);
   }
   return 0;
}
