#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "draw.h"
#include <vulkan/vulkan.h>
#include <stdbool.h>
#include "draw_vs_spv.h"
#include "draw_ps_spv.h"
#include "draw_grid_vs_spv.h"
#include "draw_mrt_ps_spv.h"

static unsigned
draw_memory_type(const VkPhysicalDeviceMemoryProperties *memory, unsigned bits,
                 VkMemoryPropertyFlags required, VkMemoryPropertyFlags preferred)
{
   unsigned fallback = UINT32_MAX;
   for (unsigned i = 0; i < memory->memoryTypeCount; ++i) {
      const VkMemoryPropertyFlags flags = memory->memoryTypes[i].propertyFlags;
      if (!(bits & (1u << i)) || (flags & required) != required)
         continue;
      if ((flags & preferred) == preferred)
         return i;
      if (fallback == UINT32_MAX)
         fallback = i;
   }
   return fallback;
}

int
run_draw(const struct config *c)
{
   VkInstance instance = VK_NULL_HANDLE;
   VkDevice device = VK_NULL_HANDLE;
   VkImage images[MAX_INFLIGHT][MAX_DRAW_TARGETS] = {0};
   VkImageView views[MAX_INFLIGHT][MAX_DRAW_TARGETS] = {0};
   VkDeviceMemory image_memory[MAX_INFLIGHT][MAX_DRAW_TARGETS] = {0};
   VkDeviceMemory readback_memory[MAX_INFLIGHT] = {0};
   VkBuffer readbacks[MAX_INFLIGHT] = {0};
   VkRenderPass render_pass = VK_NULL_HANDLE;
   VkFramebuffer framebuffers[MAX_INFLIGHT] = {0};
   VkPipelineLayout layout = VK_NULL_HANDLE;
   VkShaderModule vertex = VK_NULL_HANDLE, fragment = VK_NULL_HANDLE;
   VkPipeline pipeline = VK_NULL_HANDLE;
   VkCommandPool command_pool = VK_NULL_HANDLE;
   VkFence fences[MAX_INFLIGHT] = {0};
   VkQueryPool queries[MAX_INFLIGHT] = {0};
   VkCommandBuffer commands[MAX_INFLIGHT] = {0};
   bool coherent[MAX_INFLIGHT] = {0};
   unsigned slot_frame[MAX_INFLIGHT] = {0};
   VkPhysicalDevice *devices = NULL;
   VkQueueFamilyProperties *families = NULL;
   void *mapped = NULL;
   unsigned mapped_slot = 0;
   int result = 1;

#define DRAW_CHECK(call) do { \
   VkResult status_ = (call); \
   if (status_ != VK_SUCCESS) { \
      fprintf(stderr, "%s failed with %d at line %d\n", \
              #call, (int)status_, __LINE__); \
      goto done; \
   } \
} while (0)

   const uint64_t frames = (uint64_t)c->warmup + c->samples;
   const unsigned depth = c->inflight;
   if (!c->layers || c->layers > 64 || !c->draws || c->grid > 1 ||
       (c->targets != 1 && c->targets != MAX_DRAW_TARGETS) ||
       !c->samples || c->samples > 256 || frames > UINT32_MAX ||
       !c->width || !c->height || c->width > SIZE_MAX / 4 / c->height ||
       c->blend > 1 || !depth || depth > MAX_INFLIGHT ||
       c->warmup < depth || c->samples < depth) {
      fprintf(stderr, "Invalid Vulkan draw benchmark dimensions\n");
      goto done;
   }
   const VkDeviceSize bytes = (VkDeviceSize)c->width * c->height * 4;
   const VkDeviceSize readback_bytes = bytes < 16 ? 16 : bytes;
   VkApplicationInfo application = {
      .sType = VK_STRUCTURE_TYPE_APPLICATION_INFO,
      .pApplicationName = "translation-draw-vulkan",
      .apiVersion = VK_API_VERSION_1_1,
   };
   VkInstanceCreateInfo instance_info = {
      .sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application,
   };
   DRAW_CHECK(vkCreateInstance(&instance_info, NULL, &instance));
   uint32_t device_count = 0;
   DRAW_CHECK(vkEnumeratePhysicalDevices(instance, &device_count, NULL));
   if (!device_count) {
      fprintf(stderr, "No Vulkan physical device\n");
      goto done;
   }
   devices = calloc(device_count, sizeof(*devices));
   if (!devices)
      goto done;
   DRAW_CHECK(vkEnumeratePhysicalDevices(instance, &device_count, devices));
   VkPhysicalDevice physical = VK_NULL_HANDLE;
   uint32_t family = UINT32_MAX;
   unsigned timestamp_bits = 0;
   for (uint32_t i = 0; i < device_count && !physical; ++i) {
      uint32_t count = 0;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count, NULL);
      free(families);
      families = calloc(count, sizeof(*families));
      if (!families)
         goto done;
      vkGetPhysicalDeviceQueueFamilyProperties(devices[i], &count, families);
      for (uint32_t j = 0; j < count; ++j) {
         if (families[j].queueCount &&
             (families[j].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
             (!c->timestamps || families[j].timestampValidBits)) {
            physical = devices[i];
            family = j;
            timestamp_bits = families[j].timestampValidBits;
            break;
         }
      }
   }
   if (!physical) {
      fprintf(stderr, "No suitable Vulkan graphics queue\n");
      goto done;
   }
   VkPhysicalDeviceIDProperties id = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES,
   };
   VkPhysicalDeviceProperties2 props = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &id,
   };
   vkGetPhysicalDeviceProperties2(physical, &props);
   const VkPhysicalDeviceProperties *properties = &props.properties;
#ifdef _WIN32
   if (!id.deviceLUIDValid) {
      fprintf(stderr, "No comparable adapter LUID\n");
      goto done;
   }
   adapter(id.deviceLUID, VK_LUID_SIZE);
#else
   adapter(id.deviceUUID, VK_UUID_SIZE);
#endif
   if (c->targets > properties->limits.maxColorAttachments ||
       c->targets > properties->limits.maxFragmentOutputAttachments ||
       c->targets > properties->limits.maxFragmentCombinedOutputResources ||
       c->width > properties->limits.maxImageDimension2D ||
       c->height > properties->limits.maxImageDimension2D ||
       c->width > properties->limits.maxFramebufferWidth ||
       c->height > properties->limits.maxFramebufferHeight ||
       c->width > properties->limits.maxViewportDimensions[0] ||
       c->height > properties->limits.maxViewportDimensions[1] ||
       (double)c->width > properties->limits.viewportBoundsRange[1] ||
       (double)c->height > properties->limits.viewportBoundsRange[1]) {
      fprintf(stderr, "Vulkan draw benchmark exceeds device limits\n");
      goto done;
   }
   VkFormatProperties format;
   vkGetPhysicalDeviceFormatProperties(physical, VK_FORMAT_R8G8B8A8_UNORM, &format);
   const VkFormatFeatureFlags required_format = VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
      VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
      (c->blend ? VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT : 0);
   if ((format.optimalTilingFeatures & required_format) != required_format) {
      fprintf(stderr, "Vulkan RGBA8 render target unsupported\n");
      goto done;
   }
   fprintf(stderr, "Vulkan device=%s vendor=%04x device=%04x driver=%u "
           "queue=%u timestamp_bits=%u period_ns=%g image_bytes=%" PRIu64 "\n",
           properties->deviceName, properties->vendorID, properties->deviceID,
           properties->driverVersion, family, timestamp_bits,
           (double)properties->limits.timestampPeriod, (uint64_t)bytes);
   const float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = family, .queueCount = 1, .pQueuePriorities = &priority,
   };
   VkDeviceCreateInfo device_info = {
      .sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .queueCreateInfoCount = 1, .pQueueCreateInfos = &queue_info,
   };
   DRAW_CHECK(vkCreateDevice(physical, &device_info, NULL, &device));
   VkQueue queue;
   vkGetDeviceQueue(device, family, 0, &queue);
   VkPhysicalDeviceMemoryProperties memory_properties;
   vkGetPhysicalDeviceMemoryProperties(physical, &memory_properties);
   VkImageCreateInfo image_info = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
      .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_R8G8B8A8_UNORM,
      .extent = {c->width, c->height, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   VkBufferCreateInfo buffer_info = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = readback_bytes,
      .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT,
      .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
   };
   for (unsigned slot = 0; slot < depth; ++slot) {
      for (unsigned rt = 0; rt < c->targets; ++rt) {
         DRAW_CHECK(vkCreateImage(device, &image_info, NULL, &images[slot][rt]));
         VkMemoryRequirements requirements;
         vkGetImageMemoryRequirements(device, images[slot][rt], &requirements);
         unsigned memory_type = draw_memory_type(&memory_properties,
            requirements.memoryTypeBits, 0, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
         if (memory_type == UINT32_MAX) {
            fprintf(stderr, "No memory type for Vulkan render target\n");
            goto done;
         }
         VkMemoryAllocateInfo allocation = {
            .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
            .allocationSize = requirements.size, .memoryTypeIndex = memory_type,
         };
         DRAW_CHECK(vkAllocateMemory(device, &allocation, NULL, &image_memory[slot][rt]));
         DRAW_CHECK(vkBindImageMemory(device, images[slot][rt], image_memory[slot][rt], 0));
         VkImageViewCreateInfo view_info = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .image = images[slot][rt], .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
         };
         DRAW_CHECK(vkCreateImageView(device, &view_info, NULL, &views[slot][rt]));
      }
      VkMemoryRequirements requirements;
      DRAW_CHECK(vkCreateBuffer(device, &buffer_info, NULL, &readbacks[slot]));
      vkGetBufferMemoryRequirements(device, readbacks[slot], &requirements);
      unsigned memory_type = draw_memory_type(&memory_properties, requirements.memoryTypeBits,
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT, VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
      if (memory_type == UINT32_MAX) {
         fprintf(stderr, "No host-visible memory type for Vulkan readback\n");
         goto done;
      }
      coherent[slot] = (memory_properties.memoryTypes[memory_type].propertyFlags &
                         VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) != 0;
      VkMemoryAllocateInfo allocation = {
         .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO,
         .allocationSize = requirements.size, .memoryTypeIndex = memory_type,
      };
      DRAW_CHECK(vkAllocateMemory(device, &allocation, NULL, &readback_memory[slot]));
      DRAW_CHECK(vkBindBufferMemory(device, readbacks[slot], readback_memory[slot], 0));
   }
   VkAttachmentDescription attachment = {
      .format = VK_FORMAT_R8G8B8A8_UNORM, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
      .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
      .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
   };
   VkAttachmentDescription attachments[MAX_DRAW_TARGETS];
   VkAttachmentReference colors[MAX_DRAW_TARGETS];
   for (unsigned rt = 0; rt < c->targets; ++rt) {
      attachments[rt] = attachment;
      colors[rt] = (VkAttachmentReference){rt, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
   }
   VkSubpassDescription subpass = {
      .pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = c->targets, .pColorAttachments = colors,
   };
   VkSubpassDependency dependency = {
      .srcSubpass = VK_SUBPASS_EXTERNAL, .dstSubpass = 0,
      .srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
   };
   VkRenderPassCreateInfo pass_info = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = c->targets, .pAttachments = attachments,
      .subpassCount = 1, .pSubpasses = &subpass,
      .dependencyCount = 1, .pDependencies = &dependency,
   };
   DRAW_CHECK(vkCreateRenderPass(device, &pass_info, NULL, &render_pass));
   VkFramebufferCreateInfo framebuffer_info = {
      .sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = render_pass, .attachmentCount = c->targets,
      .width = c->width, .height = c->height, .layers = 1,
   };
   for (unsigned slot = 0; slot < depth; ++slot) {
      framebuffer_info.pAttachments = views[slot];
      DRAW_CHECK(vkCreateFramebuffer(device, &framebuffer_info, NULL, &framebuffers[slot]));
   }
   VkPipelineLayoutCreateInfo layout_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
   };
   DRAW_CHECK(vkCreatePipelineLayout(device, &layout_info, NULL, &layout));
   VkShaderModuleCreateInfo shader_info = {
      .sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = c->grid ? sizeof(draw_grid_vs_spv) : sizeof(draw_vs_spv),
      .pCode = c->grid ? draw_grid_vs_spv : draw_vs_spv,
   };
   DRAW_CHECK(vkCreateShaderModule(device, &shader_info, NULL, &vertex));
   shader_info.codeSize = c->targets == 1 ? sizeof(draw_ps_spv) : sizeof(draw_mrt_ps_spv);
   shader_info.pCode = c->targets == 1 ? draw_ps_spv : draw_mrt_ps_spv;
   DRAW_CHECK(vkCreateShaderModule(device, &shader_info, NULL, &fragment));
   VkPipelineShaderStageCreateInfo stages[] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vertex, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fragment, .pName = "main"},
   };
   VkPipelineVertexInputStateCreateInfo vertex_input = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
   };
   VkPipelineInputAssemblyStateCreateInfo assembly = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
   };
   VkViewport viewport = {0, 0, (float)c->width, (float)c->height, 0, 1};
   VkRect2D area = {{0, 0}, {c->width, c->height}};
   VkPipelineViewportStateCreateInfo viewport_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .pViewports = &viewport, .scissorCount = 1, .pScissors = &area,
   };
   VkPipelineRasterizationStateCreateInfo rasterization = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .cullMode = VK_CULL_MODE_NONE,
      .frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE, .lineWidth = 1.0f,
   };
   VkPipelineMultisampleStateCreateInfo multisample = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT,
   };
   VkPipelineDepthStencilStateCreateInfo depth_stencil = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
   };
   VkPipelineColorBlendAttachmentState blend = {
      .blendEnable = c->blend != 0,
      .srcColorBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      .colorBlendOp = VK_BLEND_OP_ADD,
      .srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE,
      .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA,
      .alphaBlendOp = VK_BLEND_OP_ADD,
      .colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                        VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT,
   };
   VkPipelineColorBlendAttachmentState blends[MAX_DRAW_TARGETS];
   for (unsigned rt = 0; rt < c->targets; ++rt)
      blends[rt] = blend;
   VkPipelineColorBlendStateCreateInfo blend_info = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = c->targets, .pAttachments = blends,
   };
   VkGraphicsPipelineCreateInfo pipeline_info = {
      .sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vertex_input,
      .pInputAssemblyState = &assembly, .pViewportState = &viewport_info,
      .pRasterizationState = &rasterization, .pMultisampleState = &multisample,
      .pDepthStencilState = &depth_stencil, .pColorBlendState = &blend_info,
      .layout = layout, .renderPass = render_pass,
   };
   DRAW_CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1,
                                       &pipeline_info, NULL, &pipeline));
   VkCommandPoolCreateInfo pool_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT,
      .queueFamilyIndex = family,
   };
   DRAW_CHECK(vkCreateCommandPool(device, &pool_info, NULL, &command_pool));
   VkCommandBufferAllocateInfo command_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = command_pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY,
      .commandBufferCount = depth,
   };
   DRAW_CHECK(vkAllocateCommandBuffers(device, &command_info, commands));
   VkFenceCreateInfo fence_info = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkQueryPoolCreateInfo query_info = {
      .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2,
   };
   for (unsigned slot = 0; slot < depth; ++slot) {
      DRAW_CHECK(vkCreateFence(device, &fence_info, NULL, &fences[slot]));
      if (c->timestamps)
         DRAW_CHECK(vkCreateQueryPool(device, &query_info, NULL, &queries[slot]));
   }
   VkCommandBufferBeginInfo begin_info = {
      .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
   };
   VkClearValue clears[MAX_DRAW_TARGETS] = {0};
   VkRenderPassBeginInfo pass_begin = {
      .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
      .renderPass = render_pass, .renderArea = area,
      .clearValueCount = c->targets, .pClearValues = clears,
   };
   VkCommandBuffer command = commands[0];
   VkSubmitInfo submit = {
      .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO,
      .commandBufferCount = 1, .pCommandBuffers = &command,
   };
   VkBufferMemoryBarrier host_barrier = {
      .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .size = readback_bytes,
   };
   for (unsigned frame = 0; frame < frames; ++frame) {
      const struct batch_window window = batch_window(c, frame);
      const unsigned slot = window.slot;
      command = commands[slot];
      pass_begin.framebuffer = framebuffers[slot];
      host_barrier.buffer = readbacks[slot];
      const uint64_t start = now_ns();
      DRAW_CHECK(vkResetCommandBuffer(command, 0));
      DRAW_CHECK(vkBeginCommandBuffer(command, &begin_info));
      if (queries[slot]) {
         vkCmdResetQueryPool(command, queries[slot], 0, 2);
         vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, queries[slot], 0);
      }
      vkCmdBeginRenderPass(command, &pass_begin, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(command, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      for (unsigned draw = 0; draw < c->draws; ++draw)
         vkCmdDraw(command, draw_vertices(c), 1, 0, 0);
      vkCmdEndRenderPass(command);
      if (queries[slot]) {
         vkCmdWriteTimestamp(command, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, queries[slot], 1);
         vkCmdCopyQueryPoolResults(command, queries[slot], 0, 2, readbacks[slot], 0, sizeof(uint64_t),
                                   VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
         vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &host_barrier, 0, NULL);
      }
      DRAW_CHECK(vkEndCommandBuffer(command));
      const uint64_t recorded = now_ns();
      DRAW_CHECK(vkResetFences(device, 1, &fences[slot]));
      DRAW_CHECK(vkQueueSubmit(queue, 1, &submit, fences[slot]));
      slot_frame[slot] = frame;
      const uint64_t submitted = now_ns();
      if (window.wait_count)
         DRAW_CHECK(vkWaitForFences(device, window.wait_count, &fences[window.wait_first],
                                     VK_TRUE, UINT64_MAX));
      const uint64_t finished = window.wait_count ? now_ns() : submitted;
      sample(c, frame, start, recorded, submitted, finished, 0);
      for (unsigned i = 0; c->timestamps && i < window.wait_count; ++i) {
         const unsigned completed = window.wait_first + i;
         mapped_slot = completed;
         DRAW_CHECK(vkMapMemory(device, readback_memory[completed], 0, VK_WHOLE_SIZE, 0, &mapped));
         if (!coherent[completed]) {
            VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
               .memory = readback_memory[completed], .size = VK_WHOLE_SIZE};
            DRAW_CHECK(vkInvalidateMappedMemoryRanges(device, 1, &range));
         }
         const uint64_t *ticks = mapped;
         const uint64_t mask = timestamp_bits == 64 ? UINT64_MAX :
                               (UINT64_C(1) << timestamp_bits) - 1;
         const uint64_t gpu = (uint64_t)((double)((ticks[1] - ticks[0]) & mask) *
                                         properties->limits.timestampPeriod + 0.5);
         vkUnmapMemory(device, readback_memory[completed]);
         mapped = NULL;
         if (slot_frame[completed] >= c->warmup)
            timings[slot_frame[completed] - c->warmup].gpu = gpu;
      }
   }
   VkImageMemoryBarrier image_barrier = {
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
   };
   VkBufferImageCopy copy = {
      .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
      .imageExtent = {c->width, c->height, 1},
   };
   for (unsigned slot = 0; slot < depth; ++slot) {
      command = commands[slot];
      host_barrier.buffer = readbacks[slot];
      for (unsigned rt = 0; rt < c->targets; ++rt) {
         image_barrier.image = images[slot][rt];
         DRAW_CHECK(vkResetCommandBuffer(command, 0));
         DRAW_CHECK(vkBeginCommandBuffer(command, &begin_info));
         vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &image_barrier);
         vkCmdCopyImageToBuffer(command, images[slot][rt], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                readbacks[slot], 1, &copy);
         vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 0, NULL, 1, &host_barrier, 0, NULL);
         DRAW_CHECK(vkEndCommandBuffer(command));
         DRAW_CHECK(vkResetFences(device, 1, &fences[slot]));
         DRAW_CHECK(vkQueueSubmit(queue, 1, &submit, fences[slot]));
         DRAW_CHECK(vkWaitForFences(device, 1, &fences[slot], VK_TRUE, UINT64_MAX));
         mapped_slot = slot;
         DRAW_CHECK(vkMapMemory(device, readback_memory[slot], 0, VK_WHOLE_SIZE, 0, &mapped));
         if (!coherent[slot]) {
            VkMappedMemoryRange range = {.sType = VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE,
               .memory = readback_memory[slot], .size = VK_WHOLE_SIZE};
            DRAW_CHECK(vkInvalidateMappedMemoryRanges(device, 1, &range));
         }
         if (verify_draw(c, mapped, (size_t)c->width * 4, slot, rt))
            goto done;
         vkUnmapMemory(device, readback_memory[slot]);
         mapped = NULL;
      }
   }
   result = 0;

done:
   if (device) {
      vkDeviceWaitIdle(device);
      if (mapped) vkUnmapMemory(device, readback_memory[mapped_slot]);
      for (unsigned slot = 0; slot < MAX_INFLIGHT; ++slot) {
         if (queries[slot]) vkDestroyQueryPool(device, queries[slot], NULL);
         if (fences[slot]) vkDestroyFence(device, fences[slot], NULL);
         if (framebuffers[slot]) vkDestroyFramebuffer(device, framebuffers[slot], NULL);
         for (unsigned rt = 0; rt < MAX_DRAW_TARGETS; ++rt) {
            if (views[slot][rt]) vkDestroyImageView(device, views[slot][rt], NULL);
            if (images[slot][rt]) vkDestroyImage(device, images[slot][rt], NULL);
            if (image_memory[slot][rt]) vkFreeMemory(device, image_memory[slot][rt], NULL);
         }
         if (readbacks[slot]) vkDestroyBuffer(device, readbacks[slot], NULL);
         if (readback_memory[slot]) vkFreeMemory(device, readback_memory[slot], NULL);
      }
      if (command_pool) vkDestroyCommandPool(device, command_pool, NULL);
      if (pipeline) vkDestroyPipeline(device, pipeline, NULL);
      if (vertex) vkDestroyShaderModule(device, vertex, NULL);
      if (fragment) vkDestroyShaderModule(device, fragment, NULL);
      if (layout) vkDestroyPipelineLayout(device, layout, NULL);
      if (render_pass) vkDestroyRenderPass(device, render_pass, NULL);
      vkDestroyDevice(device, NULL);
   }
   if (instance) vkDestroyInstance(instance, NULL);
   free(devices);
   free(families);
   return result;
#undef DRAW_CHECK
}
