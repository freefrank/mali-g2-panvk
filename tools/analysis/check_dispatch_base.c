/* Vulkan 1.4 Linux ICD regression. Build from the repository root:
 * glslangValidator -V tools/analysis/check_dispatch_base.comp --vn dispatch_base_spv -o "$OUT/dispatch_base_spv.h"
 * cc -O2 -Idriver/include -I"$OUT" tools/analysis/check_dispatch_base.c -ldl -o "$OUT/check_dispatch_base"
 * "$OUT/check_dispatch_base" path/to/driver.so [--base-first] [--direct-before-indirect]
 * The second switch isolates the transition from a nonzero base straight to
 * an indirect dispatch by interposing a regular dispatch as a control.
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

#include "dispatch_base_spv.h"

/* Same direct ICD access as vulkan_csrun.c, without a loader or ICD manifest. */
#define F(name) ((PFN_##name)get(instance, #name))
#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)

enum { PIPELINES = 4, SLOTS = 5, GROUPS = 30, LANES = 24, WORDS = 9 };
typedef uint32_t output[PIPELINES][SLOTS][GROUPS][LANES][WORDS];
static output expected;

static void
expect(unsigned batch, const uint32_t base[3], VkDispatchIndirectCommand grid)
{
   for (unsigned z = 0; z < grid.z; z++)
      for (unsigned y = 0; y < grid.y; y++)
         for (unsigned x = 0; x < grid.x; x++) {
            unsigned gx = base[0] + x, gy = base[1] + y, gz = base[2] + z;
            unsigned g = ((gz % 2) * 3 + gy % 3) * 5 + gx % 5;
            for (unsigned lane = 0; lane < LANES; lane++) {
               uint32_t values[] = {gx, gy, gz, gx * 4 + lane % 4,
                  gy * 3 + lane / 4 % 3, gz * 2 + lane / 12, grid.x, grid.y, grid.z};
               memcpy(expected[batch][grid.x - 1][g][lane], values, sizeof(values));
            }
         }
}

int
main(int argc, char **argv)
{
   unsigned base_first = 0, control = 0;
   int arg = 2;
   for (; arg < argc; arg++) {
      if (!strcmp(argv[arg], "--base-first") && !base_first)
         base_first = 1;
      else if (!strcmp(argv[arg], "--direct-before-indirect") && !control)
         control = 1;
      else
         break;
   }
   if (arg != argc) {
      fprintf(stderr, "usage: %s driver.so [--base-first] [--direct-before-indirect]\n", argv[0]);
      return 2;
   }
   void *lib = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!lib) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = dlsym(lib, "vk_icdGetInstanceProcAddr");
   if (!get) { fprintf(stderr, "Linux Vulkan ICD required\n"); return 1; }
   VkInstance instance = VK_NULL_HANDLE;
   CHECK(F(vkCreateInstance)(&(VkInstanceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &(VkApplicationInfo){.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
                                               .apiVersion = VK_API_VERSION_1_4}}, NULL, &instance));
   VkPhysicalDevice phys;
   uint32_t count = 1;
   CHECK(F(vkEnumeratePhysicalDevices)(instance, &count, &phys));
   if (!count) { fprintf(stderr, "No Vulkan device\n"); return 1; }
   VkPhysicalDeviceProperties props;
   F(vkGetPhysicalDeviceProperties)(phys, &props);
   if (props.apiVersion < VK_API_VERSION_1_4) {
      fprintf(stderr, "Vulkan 1.4 required for pipeline flags2\n");
      return 1;
   }
   VkDevice dev;
   CHECK(F(vkCreateDevice)(phys, &(VkDeviceCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = &(VkPhysicalDeviceMaintenance5Features){
         .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MAINTENANCE_5_FEATURES, .maintenance5 = VK_TRUE},
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &(VkDeviceQueueCreateInfo){
         .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
         .pQueuePriorities = &(float){1.0f}}}, NULL, &dev));
   VkQueue queue;
   F(vkGetDeviceQueue)(dev, 0, 0, &queue);

   /* The indirect arguments live just past the descriptor's range. */
   const VkDispatchIndirectCommand indirect = {3, 2, 2};
   VkBuffer buf;
   CHECK(F(vkCreateBuffer)(dev, &(VkBufferCreateInfo){
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = sizeof(output) + sizeof(indirect),
      .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT}, NULL, &buf));
   VkMemoryRequirements req;
   VkPhysicalDeviceMemoryProperties mp;
   F(vkGetBufferMemoryRequirements)(dev, buf, &req);
   F(vkGetPhysicalDeviceMemoryProperties)(phys, &mp);
   VkMemoryPropertyFlags want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   unsigned type = 0;
   while (type < mp.memoryTypeCount &&
          (!(req.memoryTypeBits & (1u << type)) || (mp.memoryTypes[type].propertyFlags & want) != want))
      type++;
   if (type == mp.memoryTypeCount) { fprintf(stderr, "No coherent host memory\n"); return 1; }
   VkDeviceMemory memory;
   CHECK(F(vkAllocateMemory)(dev, &(VkMemoryAllocateInfo){
      .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
      .memoryTypeIndex = type}, NULL, &memory));
   CHECK(F(vkBindBufferMemory)(dev, buf, memory, 0));
   void *mapped;
   CHECK(F(vkMapMemory)(dev, memory, 0, VK_WHOLE_SIZE, 0, &mapped));
   output *actual = mapped;
   memset(expected, 0xff, sizeof(expected));
   memset(actual, 0xff, sizeof(output));
   memcpy((uint8_t *)mapped + sizeof(output), &indirect, sizeof(indirect));

   VkDescriptorSetLayout set_layout;
   CHECK(F(vkCreateDescriptorSetLayout)(dev, &(VkDescriptorSetLayoutCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, .bindingCount = 1,
      .pBindings = &(VkDescriptorSetLayoutBinding){.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
         .descriptorCount = 1, .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT}}, NULL, &set_layout));
   VkDescriptorPool pool;
   CHECK(F(vkCreateDescriptorPool)(dev, &(VkDescriptorPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = 1, .poolSizeCount = 1,
      .pPoolSizes = &(VkDescriptorPoolSize){VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1}}, NULL, &pool));
   VkDescriptorSet set;
   CHECK(F(vkAllocateDescriptorSets)(dev, &(VkDescriptorSetAllocateInfo){
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, .descriptorPool = pool,
      .descriptorSetCount = 1, .pSetLayouts = &set_layout}, &set));
   F(vkUpdateDescriptorSets)(dev, 1, &(VkWriteDescriptorSet){
      .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set, .descriptorCount = 1,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &(VkDescriptorBufferInfo){buf, 0, sizeof(output)}}, 0, NULL);

   VkPipelineLayout layout;
   CHECK(F(vkCreatePipelineLayout)(dev, &(VkPipelineLayoutCreateInfo){
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &set_layout, .pushConstantRangeCount = 1,
      .pPushConstantRanges = &(VkPushConstantRange){VK_SHADER_STAGE_COMPUTE_BIT, 0, 4}}, NULL, &layout));
   VkShaderModule module;
   CHECK(F(vkCreateShaderModule)(dev, &(VkShaderModuleCreateInfo){
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = sizeof(dispatch_base_spv),
      .pCode = dispatch_base_spv}, NULL, &module));
   VkPipelineCache cache;
   CHECK(F(vkCreatePipelineCache)(dev, &(VkPipelineCacheCreateInfo){
      .sType = VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO}, NULL, &cache));
   VkPipeline pipelines[PIPELINES];
   for (unsigned i = 0; i < PIPELINES; i++) {
      VkPipelineCreateFlags flags = ((i & 1) ^ base_first) ? VK_PIPELINE_CREATE_DISPATCH_BASE_BIT : 0;
      VkPipelineCreateFlags2CreateInfo flags2 = {
         .sType = VK_STRUCTURE_TYPE_PIPELINE_CREATE_FLAGS_2_CREATE_INFO, .flags = flags};
      CHECK(F(vkCreateComputePipelines)(dev, cache, 1, &(VkComputePipelineCreateInfo){
         .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .layout = layout,
         .flags = i < 2 ? flags : 0, .pNext = i < 2 ? NULL : &flags2,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"}},
         NULL, &pipelines[i]));
   }

   VkCommandPool command_pool;
   CHECK(F(vkCreateCommandPool)(dev, &(VkCommandPoolCreateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO}, NULL, &command_pool));
   VkCommandBuffer cmd;
   CHECK(F(vkAllocateCommandBuffers)(dev, &(VkCommandBufferAllocateInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = command_pool,
      .commandBufferCount = 1}, &cmd));
   CHECK(F(vkBeginCommandBuffer)(cmd, &(VkCommandBufferBeginInfo){
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO}));
   F(vkCmdBindDescriptorSets)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
   for (uint32_t i = 0; i < PIPELINES; i++) {
      F(vkCmdBindPipeline)(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipelines[i]);
      F(vkCmdPushConstants)(cmd, layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(i), &i);
      /* Base -> direct -> base -> indirect -> direct, in disjoint output slots. */
      const uint32_t order[] = {2, 1, 4, control ? 5 : 3, control ? 3 : 5};
      for (unsigned j = 0; j < SLOTS; j++) {
         uint32_t x = order[j];
         VkDispatchIndirectCommand grid = {x, 3, 2};
         uint32_t base[3] = {0};
         if (x == 2 || x == 4) {
            if ((i & 1) ^ base_first) {
               base[0] = x;
               base[1] = x + 1;
               base[2] = x + 3;
            }
            F(vkCmdDispatchBase)(cmd, base[0], base[1], base[2], x, grid.y, grid.z);
         } else if (x == indirect.x) {
            grid = indirect;
            F(vkCmdDispatchIndirect)(cmd, buf, sizeof(output));
         } else {
            F(vkCmdDispatch)(cmd, x, grid.y, grid.z);
         }
         expect(i, base, grid);
      }
   }
   F(vkCmdPipelineBarrier)(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
      1, &(VkMemoryBarrier){.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT},
      0, NULL, 0, NULL);
   CHECK(F(vkEndCommandBuffer)(cmd));
   CHECK(F(vkQueueSubmit)(queue, 1, &(VkSubmitInfo){.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &cmd}, VK_NULL_HANDLE));
   CHECK(F(vkQueueWaitIdle)(queue));

   for (unsigned i = 0; i < PIPELINES; i++)
      for (unsigned slot = 0; slot < SLOTS; slot++)
         for (unsigned g = 0; g < GROUPS; g++)
            for (unsigned lane = 0; lane < LANES; lane++)
               for (unsigned w = 0; w < WORDS; w++) {
                  uint32_t got = (*actual)[i][slot][g][lane][w];
                  uint32_t ref = expected[i][slot][g][lane][w];
                  if (got != ref) {
                     fprintf(stderr, "pipeline=%u grid_x=%u group_slot=%u lane=%u word=%u got=%u expected=%u\n",
                             i, slot + 1, g, lane, w, got, ref);
                     return 1;
                  }
               }
   printf("DISPATCH_BASE_PASS device=%s base_first=%u direct_before_indirect=%u "
          "pipelines=%u dispatches=%u words=%zu\n", props.deviceName, base_first,
          control, PIPELINES, PIPELINES * SLOTS, sizeof(output) / sizeof(uint32_t));
   F(vkDestroyCommandPool)(dev, command_pool, NULL);
   for (unsigned i = 0; i < PIPELINES; i++)
      F(vkDestroyPipeline)(dev, pipelines[i], NULL);
   F(vkDestroyPipelineCache)(dev, cache, NULL);
   F(vkDestroyShaderModule)(dev, module, NULL);
   F(vkDestroyPipelineLayout)(dev, layout, NULL);
   F(vkDestroyDescriptorPool)(dev, pool, NULL);
   F(vkDestroyDescriptorSetLayout)(dev, set_layout, NULL);
   F(vkUnmapMemory)(dev, memory);
   F(vkDestroyBuffer)(dev, buf, NULL);
   F(vkFreeMemory)(dev, memory, NULL);
   F(vkDestroyDevice)(dev, NULL);
   F(vkDestroyInstance)(instance, NULL);
   dlclose(lib);
   return 0;
}
