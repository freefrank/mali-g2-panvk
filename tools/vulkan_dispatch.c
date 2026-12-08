/* Cost of many small compute dispatches in one command buffer, separated by a chosen barrier,
 * timed with GPU timestamps. Mirrors the small "gmem" dispatches between TOTKDroid's passes.
 *
 * usage: vulkan_dispatch <driver.so> [count] [groups] [mode]
 *   mode 0: no barrier, 1: compute->compute shader write->read, 2: ALL_COMMANDS->ALL_COMMANDS
 *   memory barrier, 3: like 2 but every 4th dispatch only.
 * Prints DISPATCH_RESULT mode=.. count=.. per_dispatch_us=.. (best of 5).
 */
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "dispatch_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

static uint64_t
now_ns(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 2)
      return 2;
   unsigned count = argc > 2 ? strtoul(argv[2], NULL, 10) : 1000;
   unsigned groups = argc > 3 ? strtoul(argv[3], NULL, 10) : 1;
   unsigned mode = argc > 4 ? strtoul(argv[4], NULL, 10) : 2;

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
      .pApplicationName = "g2_dispatch", .apiVersion = VK_API_VERSION_1_1};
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
   VkPhysicalDeviceMemoryProperties mem_props;
   vkGetPhysicalDeviceMemoryProperties(physical, &mem_props);
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info};
   VkDevice device;
   CHECK(vkCreateDevice(physical, &device_info, NULL, &device));

   DLOAD(vkGetDeviceQueue);
   DLOAD(vkCreateBuffer);
   DLOAD(vkGetBufferMemoryRequirements);
   DLOAD(vkAllocateMemory);
   DLOAD(vkBindBufferMemory);
   DLOAD(vkMapMemory);
   DLOAD(vkCreateShaderModule);
   DLOAD(vkCreateDescriptorSetLayout);
   DLOAD(vkCreatePipelineLayout);
   DLOAD(vkCreateComputePipelines);
   DLOAD(vkCreateDescriptorPool);
   DLOAD(vkAllocateDescriptorSets);
   DLOAD(vkUpdateDescriptorSets);
   DLOAD(vkCreateCommandPool);
   DLOAD(vkAllocateCommandBuffers);
   DLOAD(vkBeginCommandBuffer);
   DLOAD(vkEndCommandBuffer);
   DLOAD(vkCmdBindPipeline);
   DLOAD(vkCmdBindDescriptorSets);
   DLOAD(vkCmdDispatch);
   DLOAD(vkCmdPipelineBarrier);
   DLOAD(vkCmdWriteTimestamp);
   DLOAD(vkCmdResetQueryPool);
   DLOAD(vkCreateQueryPool);
   DLOAD(vkGetQueryPoolResults);
   DLOAD(vkCreateFence);
   DLOAD(vkResetFences);
   DLOAD(vkQueueSubmit);
   DLOAD(vkWaitForFences);

   VkBufferCreateInfo buffer_info = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
      .size = 65536, .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
   VkBuffer buffer;
   CHECK(vkCreateBuffer(device, &buffer_info, NULL, &buffer));
   VkMemoryRequirements req;
   vkGetBufferMemoryRequirements(device, buffer, &req);
   uint32_t type = 0;
   VkMemoryPropertyFlags want = getenv("DISPATCH_DEVICE_LOCAL") ?
      VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT :
      VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
   while (type < mem_props.memoryTypeCount &&
          (!(req.memoryTypeBits & (1u << type)) ||
           (mem_props.memoryTypes[type].propertyFlags & want) != want))
      type++;
   VkMemoryAllocateInfo alloc = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
      .allocationSize = req.size, .memoryTypeIndex = type};
   VkDeviceMemory memory;
   CHECK(vkAllocateMemory(device, &alloc, NULL, &memory));
   CHECK(vkBindBufferMemory(device, buffer, memory, 0));

   VkShaderModuleCreateInfo module_info = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof(dispatch_spv), .pCode = dispatch_spv};
   VkShaderModule module;
   CHECK(vkCreateShaderModule(device, &module_info, NULL, &module));
   VkDescriptorSetLayoutBinding binding = {.binding = 0,
      .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, .descriptorCount = 1,
      .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT};
   VkDescriptorSetLayoutCreateInfo set_info = {
      .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .bindingCount = 1, .pBindings = &binding};
   VkDescriptorSetLayout set_layout;
   CHECK(vkCreateDescriptorSetLayout(device, &set_info, NULL, &set_layout));
   VkPipelineLayoutCreateInfo layout_info = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = 1, .pSetLayouts = &set_layout};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
   VkComputePipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"},
      .layout = layout};
   VkPipeline pipeline;
   CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &pipeline_info, NULL, &pipeline));

   VkDescriptorPoolSize pool_size = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1};
   VkDescriptorPoolCreateInfo pool_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
      .maxSets = 1, .poolSizeCount = 1, .pPoolSizes = &pool_size};
   VkDescriptorPool pool;
   CHECK(vkCreateDescriptorPool(device, &pool_info, NULL, &pool));
   VkDescriptorSetAllocateInfo ds_info = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &set_layout};
   VkDescriptorSet set;
   CHECK(vkAllocateDescriptorSets(device, &ds_info, &set));
   VkDescriptorBufferInfo dbi = {.buffer = buffer, .range = VK_WHOLE_SIZE};
   VkWriteDescriptorSet write = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
      .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,
      .pBufferInfo = &dbi};
   vkUpdateDescriptorSets(device, 1, &write, 0, NULL);

   VkQueryPoolCreateInfo qp_info = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2};
   VkQueryPool qp;
   CHECK(vkCreateQueryPool(device, &qp_info, NULL, &qp));

   VkCommandPoolCreateInfo cp_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .queueFamilyIndex = 0};
   VkCommandPool cp;
   CHECK(vkCreateCommandPool(device, &cp_info, NULL, &cp));
   VkCommandBufferAllocateInfo cb_info = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cb_info, &cmd));
   VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
   CHECK(vkBeginCommandBuffer(cmd, &begin));
   vkCmdResetQueryPool(cmd, qp, 0, 2);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
   vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL);
   vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 0);
   for (unsigned i = 0; i < count; i++) {
      vkCmdDispatch(cmd, groups, 1, 1);
      VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER};
      if (mode == 1) {
         mb.srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT;
         mb.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      } else if (mode == 2 || (mode == 3 && i % 4 == 3)) {
         mb.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
         mb.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                              VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 1, &mb, 0, NULL, 0, NULL);
      }
   }
   vkCmdWriteTimestamp(cmd, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, 1);
   CHECK(vkEndCommandBuffer(cmd));

   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fence_info, NULL, &fence));
   VkSubmitInfo submit = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
      .pCommandBuffers = &cmd};
   double best_gpu = 1e30, best_cpu = 1e30;
   for (int rep = 0; rep < 6; rep++) {
      uint64_t t0 = now_ns();
      CHECK(vkQueueSubmit(queue, 1, &submit, fence));
      CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(10000000000)));
      uint64_t t1 = now_ns();
      CHECK(vkResetFences(device, 1, &fence));
      uint64_t ts[2];
      CHECK(vkGetQueryPoolResults(device, qp, 0, 2, sizeof(ts), ts, sizeof(uint64_t),
                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT));
      double gpu = (double)(ts[1] - ts[0]) * props.limits.timestampPeriod / 1000.0 / count;
      double cpu = (double)(t1 - t0) / 1000.0 / count;
      if (rep == 0)
         continue; /* first run pays for pipeline and memory warm-up */
      if (gpu < best_gpu) best_gpu = gpu;
      if (cpu < best_cpu) best_cpu = cpu;
   }
   printf("DISPATCH_RESULT dev=%s mode=%u count=%u groups=%u per_dispatch_us=%.2f cpu_us=%.2f\n",
          props.deviceName, mode, count, groups, best_gpu, best_cpu);
   return 0;
}
