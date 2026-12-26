/* Does vertex work wait for the GPU work it really depends on (PANVK_G2_VT_TRACK)?
 *
 * usage: vulkan_vtdep <driver.so> [frames] [iters of the slow loops] [0 | 1 | 2]
 * Every case runs STEPS steps per frame. A step writes a value that is new each time into buffer X
 * with a slow compute shader, a slow fragment shader or a copy that itself has to wait for a slow
 * dispatch, then a full barrier, then a draw that touches none of it, another barrier, and a draw
 * whose vertex half reads X: as vertex buffer, index buffer, indirect arguments, uniform or
 * storage buffer, through its address (from a push constant or a uniform buffer), or whose
 * fragment shader reads it as uniform buffer. The value ends up in one
 * pixel per step. Two more cases: war (a vertex shader overwrites what a slow fragment shader of
 * the pass before still reads) and chain (compute, vertex and fragment shader add one in turn).
 * The position of those triangles depends on the value too, as varyings may be shaded much later.
 * via: compute writes X, a barrier from compute to vertex, one from vertex to fragment, and a fragment
 *   shader that loads X: only the two together order them.
 * through: a slow fragment shader writes X, a barrier from fragment to vertex, one from vertex to
 *   compute, and a compute shader that loads X.
 * host: the host writes a value next to what a slow fragment shader, already submitted, keeps
 *   loading; a draw submitted after that reads it in its vertex shader.
 * tex: the value goes into an image instead (a slow fragment shader draws it, a compute shader stores it, a
 *   copy puts it there) and the vertex shader reads that image.
 * ximg: like copy, but the copy that writes X reads an image (vkCmdCopyImageToBuffer); with tex, a copy from
 *   that image (vkCmdCopyImage) puts the value into an image that is no render target.
 * fill: like copy, but vkCmdFillBuffer writes the value into all of X; only the readers of one word (uniform,
 *   storage buffer, address) take part.
 * dvs: a copy puts the value into X, a vertex shader reads it (uniform buffer, or vertex buffer) into a varying,
 *   and the copy of the next step overwrites X. With deferred vertex shading the varyings are only shaded when
 *   the fragment subqueue gets to the draw; a slow pass that touches nothing of X holds that up, and the next
 *   copy still has to wait for it.
 * mrg: passes on the same attachments one after another, each a copy putting the value into X, a barrier, a pass
 *   whose fragment shader (storage buffer, at an offset the command stream cannot copy ahead) or vertex shader
 *   (vertex buffer) reads it, a barrier: a driver that
 *   lets the next pass go on with the one before must still keep each copy between the two.
 *   ringvb, ringfs: the same with a place of its own in a large buffer for each copy, which is long and has the
 *   value at its end: here the passes can go on, and each has to see its copy all the same. store: the fragment
 *   shader of one pass writes X, slowly, that of the next reads it. img: one pass draws the value, a copy takes
 *   it from there into X, the next pass reads that. war: a slow fragment shader reads X, a barrier from it to
 *   vertex shaders and one to compute and copies, the command buffer ends, and the next one overwrites X.
 *   imgcs, imgcs2, imgtwo: like img, but a compute shader samples the image, after a barrier from colour output
 *   to compute shaders only; after one that makes nothing visible and a second one from compute to compute that
 *   does; after one to vertex shaders that makes nothing visible and then the usual one. The pass has loaded the
 *   old pixels through the texture cache. warfs: a slow fragment shader reads X, and after a barrier the one of
 *   the next pass on the same target, in a tile far away, overwrites X at once. imgfs, imgfs2: like img, but the
 *   fragment shader of the next pass samples the image, after a barrier from colour output to fragment shaders
 *   only, or after the usual one. self: one pass draws the value, slowly, and the next one on the same target
 *   samples it there from a tile far away (a feedback loop; panvk needs no usage or pipeline flag for it).
 *   selfwar: a pass slowly samples its own target in a tile far away, and after a barrier the next pass on that
 *   target overwrites that tile at once. imgwar: the same, but the pass that samples it draws to another target.
 *   full: a copy puts the value into X, then six copies elsewhere, each with a barrier, a pass and a barrier, none
 *   of which has to wait for anything, then a slow fragment shader reads X, and the copy of the next step
 *   overwrites it: a driver that keeps count of the waits it left out must not lose this one.
 *   vswr: a slow vertex shader writes the value into X, a barrier from everything to copies, a copy elsewhere, a
 *   barrier from copies to everything, and a vertex shader reads X: the vertex work follows its own only through
 *   the copy. vswar: the same way, but the first one slowly reads X and the second one overwrites it. vscopy: a
 *   slow vertex shader reads X, and the copy of the next step overwrites it. vsrc: a slow vertex shader writes
 *   the value into X, a copy takes it from there to a place of its own, and the next pass reads that. vfwar, vfcp:
 *   like vswar and vscopy, but no copy in between: a barrier from everything to fragment stages, and one from
 *   those to vertex shaders or to copies. Nothing the fragment work touches gives the order away. vslate: a slow
 *   pass that has nothing to do with X, a copy puts the value there, a vertex shader reads it into a varying (from a
 *   storage buffer: a uniform at a constant offset is fetched long before), and
 *   after a barrier from vertex stages to copies only the next copy overwrites X: varyings may be shaded when the
 *   fragment work gets there. vinv: the same with an image, and the barrier after the copy goes to vertex
 *   shaders only. cinv: a compute shader writes an image, another samples it, twice in a row, the second time
 *   with the value, so that nothing but compute work is there to make the second write visible. cfv: a slow
 *   compute shader writes X, a barrier from compute to fragment, one from fragment to vertex, and a vertex shader
 *   reads it. vcol: a slow vertex shader reads X, and after a barrier from colour output, which comes after it, to
 *   copies the next copy overwrites X. vcv: like vslate, but a vertex shader overwrites X, after a barrier from
 *   vertex to compute, a dispatch elsewhere and one from compute to vertex. fvcp: a slow fragment shader writes X,
 *   a barrier from it to indirect arguments, one from those to copies, and a copy takes the value from X to a
 *   place of its own, which the next pass reads. cp<reader>:
 *   a slow vertex shader that never touches X, a draw behind it in the same pass that reads X one of the ways
 *   above, and the copy of the next step overwrites X.
 * Each frame is cut into 4 command buffers, half of the cuts between a write and its read. The last
 * argument 1 cuts at every such place, 2 also submits each command buffer on its own, with no wait
 * in between.
 * VTDEP_ONLY=75 VTDEP_CINV_INDIRECT=0|1|2 runs cinv with direct sampling, indirect sampling,
 *   or indirect sampling with every other second read disabled by a zero group count.
 *   Setting VTDEP_CINV_INDIRECT also prints submit-to-fence times for each cinv frame.
 * VTDEP_PUSH=1 in the environment binds the descriptors with vkCmdPushDescriptorSetKHR instead of a set, and
 * pushes them again before every draw and dispatch (Eden binds everything this way).
 * VTDEP_COPYBAR=1: in the dvs cases and in fs, vb, ringvb, ringfs and full of mrg, the barrier before a copy goes
 * from everything to copies only, and the one after it from copies to everything (Eden's, around each copy).
 * VTDEP_EVENT puts an event next to the barrier after each write (Eden sets and waits ~70 per frame):
 * 1: the barrier, then an event from compute to compute that orders nothing of the case;
 * 2: a barrier from everything to the compute shader only, then an event from the compute shader to
 *   everything (vkCmdSetEvent2 / vkCmdWaitEvents2): only the two together order the read after the write;
 * 3: like 2, and the command buffer resets the events at the end of the frame, after compute (the other
 *   modes reset them on the host);
 * 4: like 2 with vkCmdSetEvent / vkCmdWaitEvents, which the runtime turns into a wait on the event for the
 *   source stages and a pipeline barrier from there to the destination stages;
 * 5, 6: like 2 and 4, but the event goes from everything to everything (Eden's wait for idle).
 * VTDEP_ONLY=<n> runs case n alone (they count from 0 in the order printed, skipped ones included) and prints
 *   every wrong step.
 * Prints one line per case: "<writer>-<reader> bad=<wrong steps>/<steps>", then VTDEP_RESULT.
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
#include <unistd.h>

#include "vtdep_spv.h"

#define STEPS 32
#define CMDS (2 * STEPS + 2)
#define X_SIZE 256
#define DUMMY 64
#define BIG 512
/* mrg-ring: what each copy moves; its last X_SIZE bytes are what the pass is given. */
#define SLOT (512 * 1024)

#define CHECK(call) do { VkResult r_ = (call); if (r_ != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r_); exit(1); } } while (0)

#define DEVICE_FUNCS(F) \
   F(vkGetDeviceQueue) F(vkCreateBuffer) F(vkGetBufferMemoryRequirements) F(vkAllocateMemory) \
   F(vkBindBufferMemory) F(vkMapMemory) F(vkCreateImage) F(vkGetImageMemoryRequirements) \
   F(vkBindImageMemory) F(vkCreateImageView) F(vkCreateRenderPass) F(vkCreateFramebuffer) \
   F(vkCreateShaderModule) F(vkCreatePipelineLayout) F(vkCreateGraphicsPipelines) \
   F(vkCreateComputePipelines) F(vkCreateDescriptorSetLayout) F(vkCreateDescriptorPool) \
   F(vkAllocateDescriptorSets) F(vkUpdateDescriptorSets) F(vkCreateCommandPool) \
   F(vkAllocateCommandBuffers) F(vkBeginCommandBuffer) F(vkEndCommandBuffer) \
   F(vkCmdCopyBuffer) F(vkCmdFillBuffer) F(vkCmdPipelineBarrier) F(vkCmdBeginRenderPass) \
   F(vkCmdEndRenderPass) F(vkCmdBindPipeline) F(vkCmdPushConstants) F(vkCmdDraw) \
   F(vkCmdDrawIndexed) F(vkCmdDrawIndirect) F(vkCmdBindVertexBuffers) F(vkCmdBindIndexBuffer) \
   F(vkCmdSetScissor) F(vkCmdSetViewport) F(vkCmdCopyImageToBuffer) F(vkCmdBindDescriptorSets) \
   F(vkCmdDispatch) F(vkCmdDispatchIndirect) F(vkCreateQueryPool) F(vkCmdResetQueryPool) F(vkCmdCopyQueryPoolResults) F(vkCreateSampler) F(vkCmdCopyBufferToImage) F(vkCmdCopyImage) F(vkCreateFence) F(vkResetFences) F(vkWaitForFences) F(vkQueueSubmit) \
   F(vkGetBufferDeviceAddress) F(vkCreateEvent) F(vkCmdSetEvent) F(vkCmdWaitEvents) F(vkResetEvent)
#define F(n) static PFN_##n n;
DEVICE_FUNCS(F)
#undef F

static VkDevice device;
static VkPhysicalDeviceMemoryProperties mp;
static VkRenderPass render_pass;
static VkPipelineLayout layout;

static uint32_t
memory_type(uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp.memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp.memoryTypes[t].propertyFlags & want) == want)
         return t;
   return 0;
}

static VkBuffer
buffer(VkDeviceSize size, VkBufferUsageFlags usage, void **map)
{
   VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size, .usage = usage};
   VkBuffer b;
   VkDeviceMemory m;
   VkMemoryRequirements mr;
   CHECK(vkCreateBuffer(device, &bci, NULL, &b));
   vkGetBufferMemoryRequirements(device, b, &mr);
   VkMemoryAllocateFlagsInfo fl = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
      .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .pNext = usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT ? &fl : NULL,
      .memoryTypeIndex = memory_type(mr.memoryTypeBits, map ?
         VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT :
         VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
   CHECK(vkAllocateMemory(device, &ai, NULL, &m));
   CHECK(vkBindBufferMemory(device, b, m, 0));
   if (map)
      CHECK(vkMapMemory(device, m, 0, size, 0, map));
   return b;
}

static VkFramebuffer
target(uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImage *image, VkImageView *view_out)
{
   VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R32_UINT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
      .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | usage};
   VkMemoryRequirements mr;
   VkDeviceMemory m;
   VkImageView view;
   VkFramebuffer fb;
   CHECK(vkCreateImage(device, &ici, NULL, image));
   vkGetImageMemoryRequirements(device, *image, &mr);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
   CHECK(vkAllocateMemory(device, &ai, NULL, &m));
   CHECK(vkBindImageMemory(device, *image, m, 0));
   VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = *image,
      .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
      .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
   CHECK(vkCreateImageView(device, &vci, NULL, &view));
   VkFramebufferCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = render_pass, .attachmentCount = 1, .pAttachments = &view, .width = w, .height = h, .layers = 1};
   CHECK(vkCreateFramebuffer(device, &fci, NULL, &fb));
   if (view_out)
      *view_out = view;
   return fb;
}

/* An R32_UINT image that is no render target, so that a copy into it takes no framebuffer CRC with it. */
static VkImage
plain_image(uint32_t w, uint32_t h, VkImageUsageFlags usage, VkImageView *view_out)
{
   VkImageCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
      .format = VK_FORMAT_R32_UINT, .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1,
      .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL, .usage = usage};
   VkMemoryRequirements mr;
   VkDeviceMemory m;
   VkImage image;
   CHECK(vkCreateImage(device, &ici, NULL, &image));
   vkGetImageMemoryRequirements(device, image, &mr);
   VkMemoryAllocateInfo ai = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = mr.size,
      .memoryTypeIndex = memory_type(mr.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
   CHECK(vkAllocateMemory(device, &ai, NULL, &m));
   CHECK(vkBindImageMemory(device, image, m, 0));
   if (view_out) {
      VkImageViewCreateInfo vci = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
         .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = VK_FORMAT_R32_UINT,
         .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
      CHECK(vkCreateImageView(device, &vci, NULL, view_out));
   }
   return image;
}

static VkShaderModule
module(const uint32_t *code, size_t size)
{
   VkShaderModuleCreateInfo smi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = size, .pCode = code};
   VkShaderModule m;
   CHECK(vkCreateShaderModule(device, &smi, NULL, &m));
   return m;
}

static VkPipeline
graphics(VkShaderModule vs, VkShaderModule fs, int vb)
{
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_VERTEX_BIT,
       .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, .stage = VK_SHADER_STAGE_FRAGMENT_BIT,
       .module = fs, .pName = "main"}};
   VkVertexInputBindingDescription vbd = {0, 4, VK_VERTEX_INPUT_RATE_INSTANCE};
   VkVertexInputAttributeDescription vad = {0, 0, VK_FORMAT_R32_UINT, 0};
   VkPipelineVertexInputStateCreateInfo vi = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO,
      .vertexBindingDescriptionCount = vb, .pVertexBindingDescriptions = &vbd,
      .vertexAttributeDescriptionCount = vb, .pVertexAttributeDescriptions = &vad};
   VkPipelineInputAssemblyStateCreateInfo ia = {.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
      .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
   VkPipelineViewportStateCreateInfo vp = {.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO,
      .viewportCount = 1, .scissorCount = 1};
   VkPipelineRasterizationStateCreateInfo rs = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
      .polygonMode = VK_POLYGON_MODE_FILL, .lineWidth = 1.0f};
   VkPipelineMultisampleStateCreateInfo ms = {.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
      .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
   VkPipelineColorBlendAttachmentState ba = {.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cb = {.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &ba};
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vi, .pInputAssemblyState = &ia,
      .pViewportState = &vp, .pRasterizationState = &rs, .pMultisampleState = &ms, .pColorBlendState = &cb,
      .pDynamicState = &ds, .layout = layout, .renderPass = render_pass};
   VkPipeline p;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &p));
   return p;
}

static VkPipeline
compute(VkShaderModule cs)
{
   VkComputePipelineCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
      .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"},
      .layout = layout};
   VkPipeline p;
   CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &cpi, NULL, &p));
   return p;
}

static void
barrier(VkCommandBuffer cmd)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                        1, &b, 0, NULL, 0, NULL);
}

/* VTDEP_EVENT: in place of the barrier after a write. */
static PFN_vkCmdSetEvent2KHR set_event2;
static PFN_vkCmdWaitEvents2KHR wait_events2;
static PFN_vkCmdResetEvent2KHR reset_event2;

static void
event_step(VkCommandBuffer cmd, int mode, VkEvent ev)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
      .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT};

   if (mode == 1) {
      barrier(cmd);
      vkCmdSetEvent(cmd, ev, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
      vkCmdWaitEvents(cmd, 1, &ev, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                      1, &b, 0, NULL, 0, NULL);
      return;
   }
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                        1, &b, 0, NULL, 0, NULL);
   if (mode == 4 || mode == 6) {
      const VkPipelineStageFlags from = mode == 6 ? VK_PIPELINE_STAGE_ALL_COMMANDS_BIT :
                                                    VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
      vkCmdSetEvent(cmd, ev, from);
      vkCmdWaitEvents(cmd, 1, &ev, from, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                      1, &b, 0, NULL, 0, NULL);
      return;
   }
   VkMemoryBarrier2 b2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
      .srcStageMask = mode == 5 ? VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
      .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT,
      .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
      .dstAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_MEMORY_READ_BIT};
   VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
      .pMemoryBarriers = &b2};
   set_event2(cmd, ev, &di);
   wait_events2(cmd, 1, &ev, &di);
}

static void
stage_barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = sa,
      .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
   vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &b, 0, NULL, 0, NULL);
}

/* With no access in the second scope: only what follows makes the write visible. */
static void
avail_barrier(VkCommandBuffer cmd, VkPipelineStageFlags src, VkAccessFlags sa, VkPipelineStageFlags dst)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = sa};
   vkCmdPipelineBarrier(cmd, src, dst, 0, 1, &b, 0, NULL, 0, NULL);
}

static void
to_copy(VkCommandBuffer cmd)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                        1, &b, 0, NULL, 0, NULL);
}

static void
from_copy(VkCommandBuffer cmd)
{
   VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER, .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
      .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
   vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                        1, &b, 0, NULL, 0, NULL);
}

static void
pass(VkCommandBuffer cmd, VkFramebuffer fb, uint32_t w, uint32_t h, uint32_t x, uint32_t sw, uint32_t sh,
     VkPipeline p)
{
   VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO, .renderPass = render_pass,
      .framebuffer = fb, .renderArea = {{0, 0}, {w, h}}};
   VkViewport vp = {0, 0, w, h, 0, 1};
   VkRect2D sc = {{x, 0}, {sw, sh}};
   vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
   vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p);
   vkCmdSetViewport(cmd, 0, 1, &vp);
   vkCmdSetScissor(cmd, 0, 1, &sc);
}

/* W_FILL writes buffers only, and the same word everywhere: only readers of word 8 take it. */
enum { W_COMP, W_FRAG, W_COPY, W_XIMG, W_FILL, W_COUNT, W_IMG = W_FILL };
enum { M_FS, M_VB, M_RINGVB, M_RINGFS, M_STORE, M_IMG, M_WAR, M_IMGCS, M_IMGCS2, M_IMGTWO, M_WARFS, M_IMGFS, M_IMGFS2, M_SELF,
       M_SELFWAR, M_IMGWAR, M_FULL, M_VSWR, M_VSWAR, M_VSCOPY, M_VSRC, M_VFWAR, M_VFCP, M_VSLATE, M_VINV, M_CINV, M_CFV, M_VCOL, M_VCV, M_FVCP, M_TSCOPY, M_EVFLUSH, M_CP, M_COUNT = M_CP + 8 };
static const char *mname[] = {"fs", "vb", "ringvb", "ringfs", "store", "img", "war", "imgcs", "imgcs2", "imgtwo", "warfs",
                              "imgfs", "imgfs2", "self", "selfwar", "imgwar", "full", "vswr", "vswar", "vscopy", "vsrc", "vfwar", "vfcp",
                              "vslate", "vinv", "cinv", "cfv", "vcol", "vcv", "fvcp", "tscopy", "evflush",
                              "cpvb", "cpib", "cpind", "cpvsubo", "cpvsssbo", "cpfsubo", "cpbda", "cpbdau"};
enum { R_VB, R_IB, R_IND, R_VSUBO, R_VSSSBO, R_FSUBO, R_BDA, R_BDAU, R_COUNT };
static const char *wname[] = {"comp", "frag", "copy", "ximg", "fill"};
static const char *rname[] = {"vb", "ib", "ind", "vsubo", "vsssbo", "fsubo", "bda", "bdau"};

static uint64_t
now_ns(void)
{
   struct timespec ts;
   if (clock_gettime(CLOCK_MONOTONIC_RAW, &ts)) {
      perror("clock_gettime");
      exit(1);
   }
   return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 2) {
      fprintf(stderr, "usage: %s driver.so [frames] [iters] [0|1|2]\n", argv[0]);
      return 2;
   }
   const uint32_t frames = argc > 2 ? strtoul(argv[2], NULL, 10) : 10;
   const uint32_t iters = argc > 3 ? strtoul(argv[3], NULL, 10) : 20000;
   const uint32_t many = argc > 4 ? strtoul(argv[4], NULL, 10) : 0;
   const char *limit_env = getenv("VTDEP_MAX_CBS");
   uint32_t max_cbs = CMDS;
   if (limit_env) {
      char *end;
      unsigned long limit = strtoul(limit_env, &end, 10);
      if (!limit || limit > CMDS || *end) {
         fprintf(stderr, "VTDEP_MAX_CBS must be in 1..%u\n", (unsigned)CMDS);
         return 2;
      }
      max_cbs = limit;
   }
   const char *push_env = getenv("VTDEP_PUSH");
   const int push = push_env && atoi(push_env);
   const char *event_env = getenv("VTDEP_EVENT");
   const int evmode = event_env ? atoi(event_env) : 0;
   const char *copybar_env = getenv("VTDEP_COPYBAR");
   const int copybar_on = copybar_env && atoi(copybar_env);
   const char *cinv_env = getenv("VTDEP_CINV_INDIRECT");
   if (cinv_env && (cinv_env[0] < '0' || cinv_env[0] > '2' || cinv_env[1])) {
      fprintf(stderr, "VTDEP_CINV_INDIRECT must be 0, 1 or 2\n");
      return 2;
   }
   const int cinv_mode = cinv_env ? cinv_env[0] - '0' : 0;

   void *library = dlopen(argv[1], RTLD_NOW | RTLD_LOCAL);
   if (!library) { fprintf(stderr, "%s\n", dlerror()); return 1; }
   PFN_vkGetInstanceProcAddr get = (PFN_vkGetInstanceProcAddr)dlsym(library, "vk_icdGetInstanceProcAddr");
   PFN_vkCreateInstance create = NULL;
   if (!get) {
      hwvulkan_device_t *hal = NULL;
      hwvulkan_module_t *mod = dlsym(library, HAL_MODULE_INFO_SYM_AS_STR);
      if (!mod || mod->common.methods->open(&mod->common, HWVULKAN_DEVICE_0, (hw_device_t **)&hal))
         return 1;
      get = hal->GetInstanceProcAddr;
      create = hal->CreateInstance;
   }
   if (!create)
      create = (PFN_vkCreateInstance)get(NULL, "vkCreateInstance");
   VkApplicationInfo app = {.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO, .pApplicationName = "g2_vtdep",
      .apiVersion = VK_API_VERSION_1_2};
   VkInstanceCreateInfo ici = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, .pApplicationInfo = &app};
   VkInstance instance;
   CHECK(create(&ici, NULL, &instance));
#define I(n) PFN_##n n = (PFN_##n)get(instance, #n)
   I(vkEnumeratePhysicalDevices); I(vkGetPhysicalDeviceMemoryProperties); I(vkGetPhysicalDeviceFeatures);
   I(vkCreateDevice); I(vkGetDeviceProcAddr);
   uint32_t n = 1;
   VkPhysicalDevice physical;
   VkResult en = vkEnumeratePhysicalDevices(instance, &n, &physical);
   if (en != VK_SUCCESS && en != VK_INCOMPLETE) return 1;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceFeatures have, want = {0};
   vkGetPhysicalDeviceFeatures(physical, &have);
   if (!have.vertexPipelineStoresAndAtomics || !have.fragmentStoresAndAtomics) {
      fprintf(stderr, "no shader stores\n");
      return 1;
   }
   want.vertexPipelineStoresAndAtomics = want.fragmentStoresAndAtomics = VK_TRUE;
   want.robustBufferAccess = VK_TRUE;
   float prio = 1.0f;
   VkDeviceQueueCreateInfo qi = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO, .queueCount = 1,
      .pQueuePriorities = &prio};
   VkPhysicalDeviceBufferDeviceAddressFeatures bda = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES, .bufferDeviceAddress = VK_TRUE};
   const int sync2 = 1;
   VkPhysicalDeviceSynchronization2FeaturesKHR s2f = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES_KHR, .synchronization2 = VK_TRUE};
   const char *exts[2];
   uint32_t ext_count = 0;
   if (push)
      exts[ext_count++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
   if (sync2) {
      exts[ext_count++] = VK_KHR_SYNCHRONIZATION_2_EXTENSION_NAME;
      bda.pNext = &s2f;
   }
   VkDeviceCreateInfo di = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO, .pNext = &bda, .queueCreateInfoCount = 1,
      .pQueueCreateInfos = &qi, .pEnabledFeatures = &want, .enabledExtensionCount = ext_count,
      .ppEnabledExtensionNames = exts};
   CHECK(vkCreateDevice(physical, &di, NULL, &device));
#define F(n) n = (PFN_##n)vkGetDeviceProcAddr(device, #n); if (!n) { fprintf(stderr, "%s missing\n", #n); return 1; }
   DEVICE_FUNCS(F)
#undef F
   PFN_vkCmdPushDescriptorSetKHR vkCmdPushDescriptorSetKHR = NULL;
   if (push && !(vkCmdPushDescriptorSetKHR =
                    (PFN_vkCmdPushDescriptorSetKHR)vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetKHR"))) {
      fprintf(stderr, "vkCmdPushDescriptorSetKHR missing\n");
      return 1;
   }
   if (sync2 && (!(set_event2 = (PFN_vkCmdSetEvent2KHR)vkGetDeviceProcAddr(device, "vkCmdSetEvent2KHR")) ||
                 !(wait_events2 = (PFN_vkCmdWaitEvents2KHR)vkGetDeviceProcAddr(device, "vkCmdWaitEvents2KHR")) ||
                 !(reset_event2 = (PFN_vkCmdResetEvent2KHR)vkGetDeviceProcAddr(device, "vkCmdResetEvent2KHR")))) {
      fprintf(stderr, "synchronization2 missing\n");
      return 1;
   }
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);

   const VkBufferUsageFlags all = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT |
      VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
      VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT;
   uint32_t *staging, *readback, *host;
   VkDeviceAddress *addr;
   VkBuffer x = buffer(X_SIZE, all | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT, NULL), y = buffer(X_SIZE, all, NULL);
   VkBuffer p = buffer(X_SIZE, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT, (void **)&addr);
   VkBuffer h = buffer(X_SIZE, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, (void **)&host);
   VkBufferDeviceAddressInfo bai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, .buffer = x};
   addr[0] = vkGetBufferDeviceAddress(device, &bai);
   memset(host, 0, X_SIZE);
   VkBuffer s = buffer(X_SIZE * STEPS, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, (void **)&staging);
   uint32_t *ring_staging;
   VkBuffer ring = buffer(SLOT * STEPS, all, NULL);
   VkBuffer ring_s = buffer(SLOT * STEPS, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, (void **)&ring_staging);
   VkBuffer r = buffer(2 * X_SIZE + STEPS * 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT, (void **)&readback);

   VkAttachmentDescription att = {.format = VK_FORMAT_R32_UINT, .samples = VK_SAMPLE_COUNT_1_BIT,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
      .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE, .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   VkAttachmentReference ref = {0, VK_IMAGE_LAYOUT_GENERAL};
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS, .colorAttachmentCount = 1,
      .pColorAttachments = &ref};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO, .attachmentCount = 1,
      .pAttachments = &att, .subpassCount = 1, .pSubpasses = &sub};
   CHECK(vkCreateRenderPass(device, &rpi, NULL, &render_pass));
   VkImage out_img, dummy_img, tex_img;
   VkImageView tex_view;
   VkFramebuffer out = target(STEPS, 1, 0, &out_img, NULL), dummy = target(DUMMY, DUMMY, 0, &dummy_img, NULL);
   VkImage big_img, strip_img;
   VkImageView strip_view, big_view;
   VkFramebuffer strip = target(STEPS, 1, VK_IMAGE_USAGE_SAMPLED_BIT, &strip_img, &strip_view);
   VkFramebuffer big = target(BIG, DUMMY, VK_IMAGE_USAGE_SAMPLED_BIT, &big_img, &big_view);
   VkFramebuffer tex = target(DUMMY, DUMMY, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT, &tex_img, &tex_view);
   VkImageView tex2_view;
   VkImage src_img = plain_image(16, 1, VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, NULL);
   VkImage tex2_img = plain_image(DUMMY, DUMMY, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                  &tex2_view);

   const VkDescriptorType types[7] = {VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,
                                      VK_DESCRIPTOR_TYPE_STORAGE_BUFFER};
   VkDescriptorSetLayoutBinding binds[7];
   for (uint32_t i = 0; i < 7; i++)
      binds[i] = (VkDescriptorSetLayoutBinding){i, types[i], 1, VK_SHADER_STAGE_ALL, NULL};
   VkDescriptorSetLayoutCreateInfo sli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
      .flags = push ? VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR : 0, .bindingCount = 7, .pBindings = binds};
   VkDescriptorSetLayout sl;
   CHECK(vkCreateDescriptorSetLayout(device, &sli, NULL, &sl));
   VkPushConstantRange pcr = {VK_SHADER_STAGE_ALL, 0, 24};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1,
      .pSetLayouts = &sl, .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkDescriptorPoolSize ps[4] = {{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 3 * (STEPS + 1)},
                                 {VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2 * (STEPS + 1)},
                                 {VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, STEPS + 1},
                                 {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, STEPS + 1}};
   VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, .maxSets = STEPS + 1,
      .poolSizeCount = 4, .pPoolSizes = ps};
   VkDescriptorPool pool = VK_NULL_HANDLE;
   if (!push)
      CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
   VkDescriptorSetAllocateInfo dai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
      .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &sl};
   /* ring_sets: binding 0 is the place of the step in the ring. */
   VkDescriptorSet set = VK_NULL_HANDLE, ring_sets[STEPS] = {0};
   if (!push)
      CHECK(vkAllocateDescriptorSets(device, &dai, &set));
   for (uint32_t k = 0; !push && k < STEPS; k++)
      CHECK(vkAllocateDescriptorSets(device, &dai, &ring_sets[k]));
   VkDescriptorBufferInfo dbi[7] = {{x, 0, X_SIZE}, {x, 0, X_SIZE}, {y, 0, X_SIZE}, {0}, {0}, {p, 0, X_SIZE},
                                    {h, 0, X_SIZE}};
   VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
   VkSampler sampler;
   CHECK(vkCreateSampler(device, &sci, NULL, &sampler));
   VkDescriptorImageInfo dii = {sampler, tex_view, VK_IMAGE_LAYOUT_GENERAL}, dii3 = dii;
   /* With push descriptors these are pushed at every draw and dispatch; binding 3 changes per case. */
   VkWriteDescriptorSet writes[7];
   for (uint32_t i = 0; i < 7; i++) {
      writes[i] = (VkWriteDescriptorSet){.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = set,
         .dstBinding = i, .descriptorCount = 1, .descriptorType = types[i]};
      if (i == 3)
         writes[i].pImageInfo = &dii3;
      else if (i == 4)
         writes[i].pImageInfo = &dii;
      else
         writes[i].pBufferInfo = &dbi[i];
      if (!push)
         vkUpdateDescriptorSets(device, 1, &writes[i], 0, NULL);
      for (uint32_t k = 0; !push && k < STEPS; k++) {
         VkWriteDescriptorSet w = writes[i];
         VkDescriptorBufferInfo place = {ring, (k + 1) * SLOT - X_SIZE, X_SIZE};
         w.dstSet = ring_sets[k];
         if (i == 0)
            w.pBufferInfo = &place;
         vkUpdateDescriptorSets(device, 1, &w, 0, NULL);
      }
   }

#define M(n) module(n##_spv, sizeof(n##_spv))
   VkShaderModule fs = M(fs), plain = M(vs_plain), vs_index = M(vs_index);
   VkPipeline c_write = compute(M(comp)), c_slow_y = compute(M(comp_y)), c_chain = compute(M(comp_chain));
   VkPipeline g_write = graphics(plain, M(wfrag), 0), g_chain_fs = graphics(plain, M(wfrag_chain), 0);
   VkPipeline g_plain = graphics(plain, fs, 0), g_chain_vs = graphics(M(vs_chain), fs, 0);
   VkPipeline g_store = graphics(M(vs_store), fs, 0), g_slow = graphics(plain, M(fs_slow), 0);
   VkPipeline g_load = graphics(plain, M(fs_load), 0);
   VkPipeline g_vs_store = graphics(M(vs_slow_store), fs, 0), g_vs_load = graphics(M(vs_slow_load), fs, 0);
   VkPipeline c_tex = compute(M(comp_tex)), g_tex = graphics(plain, M(fs_value), 0), g_use_tex = graphics(M(vs_tex), fs, 0);
   VkPipeline g_use[R_COUNT];
   g_use[R_VB] = graphics(M(vs_vb), fs, 1);
   g_use[R_IB] = g_use[R_IND] = graphics(vs_index, fs, 0);
   g_use[R_VSUBO] = graphics(M(vs_ubo), fs, 0);
   g_use[R_VSSSBO] = graphics(M(vs_ssbo), fs, 0);
   g_use[R_FSUBO] = graphics(plain, M(fs_ubo), 0);
   g_use[R_BDA] = graphics(M(vs_bda), fs, 0);
   g_use[R_BDAU] = graphics(M(vs_bdau), fs, 0);
   VkPipeline g_from_tex = graphics(plain, M(fs_from_tex), 0);
   VkPipeline g_from_slow = graphics(plain, M(fs_from_tex_slow), 0);
   VkPipeline c_from_tex = compute(M(comp_from_tex)), c_load = compute(M(comp_load)), g_host = graphics(M(vs_host), fs, 0), g_slow_host = graphics(plain, M(fs_host), 0);

   VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool cpool;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &cpool));
   VkCommandBufferAllocateInfo cai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = cpool,
      .commandBufferCount = CMDS};
   VkCommandBuffer cmds[CMDS];
   CHECK(vkAllocateCommandBuffers(device, &cai, cmds));
   VkFenceCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fi, NULL, &fence));
   VkEvent evs[STEPS] = {0};
   for (uint32_t k = 0; k < STEPS; k++) {
      VkEventCreateInfo eci = {.sType = VK_STRUCTURE_TYPE_EVENT_CREATE_INFO};
      CHECK(vkCreateEvent(device, &eci, NULL, &evs[k]));
   }

   VkQueryPoolCreateInfo qpi = {.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
      .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 1};
   VkQueryPool stamps; /* never written, only copied */
   CHECK(vkCreateQueryPool(device, &qpi, NULL, &stamps));

   uint32_t serial = 100, total_bad = 0;
   struct { uint32_t value, iters, magic, step; VkDeviceAddress addr; } pc = {0, iters, 0, 0, addr[0]};
   const VkCommandBufferBeginInfo begin = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
#define BIND() do { if (push) { \
      vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 7, writes); \
      vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 7, writes); \
   } else { \
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL); \
      vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 1, &set, 0, NULL); } } while (0)
#define PUSH(v) do { pc.value = (v); if (push) BIND(); \
   vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, 24, &pc); } while (0)
   /* A new command buffer takes over. */
#define OPEN(i) do { cmd = cmds[i]; CHECK(vkBeginCommandBuffer(cmd, &begin)); BIND(); } while (0)
#define CUT() do { if (cur + 1 < max_cbs) { CHECK(vkEndCommandBuffer(cmd)); OPEN(++cur); } } while (0)

   /* Cases: writer * R_COUNT + reader, then war, chain, via, through, the three writers of an image, then dvs
    * with a uniform buffer and with a vertex buffer, then those of mrg. */
   const uint32_t dvs0 = W_COUNT * R_COUNT + 4 + W_IMG;
   const char *only_env = getenv("VTDEP_ONLY");
   const int only = only_env ? atoi(only_env) : -1;
   for (uint32_t c = 0; c < dvs0 + 2 + M_COUNT; c++) {
      if (only >= 0 && c != (uint32_t)only)
         continue;
      const int mrg = c >= dvs0 + 2, dvs = c >= dvs0 && !mrg;
      const uint32_t mk = mrg ? c - (dvs0 + 2) : 0;
      const int time_cinv = mrg && mk == M_CINV && cinv_env;
      VkBuffer indirect = VK_NULL_HANDLE;
      VkDispatchIndirectCommand *args = NULL;
      if (time_cinv && cinv_mode)
         indirect = buffer(2 * STEPS * sizeof(*args), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT, (void **)&args);
      const int img = c >= W_COUNT * R_COUNT + 4 && !dvs && !mrg, through = c == W_COUNT * R_COUNT + 3;
      const uint32_t wr = dvs || mrg ? W_COPY : img ? c - (W_COUNT * R_COUNT + 4) : through ? W_FRAG : c / R_COUNT;
      const uint32_t rd = dvs ? (c == dvs0 ? R_VSUBO : R_VB) : mrg ? (mk >= M_CP ? mk - M_CP : mk == M_VB || mk == M_RINGVB ? R_VB : mk == M_VSLATE || mk == M_VCV ? R_VSSSBO : R_FSUBO) : c % R_COUNT;
      const int war = c == W_COUNT * R_COUNT, chain = c == W_COUNT * R_COUNT + 1,
         via = c == W_COUNT * R_COUNT + 2;
      uint32_t bad = 0, got0 = 0, want0 = 0;
      if (!img && !war && !chain && !via && !through && wr == W_FILL && rd < R_VSUBO)
         continue;

      /* ximg-tex reads the image that is no render target; nothing in flight uses the set now. */
      dii3 = (VkDescriptorImageInfo){sampler, img && wr == W_XIMG ? tex2_view
                                              : mrg && (mk == M_IMGCS || mk == M_IMGCS2 || mk == M_IMGTWO || mk == M_EVFLUSH || mk == M_IMGFS ||
                                                         mk == M_IMGFS2) ? strip_view
                                              : mrg && (mk == M_SELF || mk == M_SELFWAR || mk == M_IMGWAR) ? big_view
                                              : tex_view,
                                     VK_IMAGE_LAYOUT_GENERAL};
      if (!push)
         vkUpdateDescriptorSets(device, 1, &writes[3], 0, NULL);

      for (uint32_t f = 0; f < frames; f++) {
         uint32_t expect[STEPS], cur = 0;
         VkCommandBuffer cmd;
         OPEN(0);
         VkImageMemoryBarrier ib[7];
         const VkImage ib_img[7] = {out_img, dummy_img, tex_img, src_img, tex2_img, big_img, strip_img};
         for (uint32_t i = 0; i < 7; i++)
            ib[i] = (VkImageMemoryBarrier){.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .dstAccessMask = VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_MEMORY_READ_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
               .image = ib_img[i], .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0,
                              0, NULL, 0, NULL, 7, ib);
         if (chain) {
            vkCmdFillBuffer(cmd, x, 0, X_SIZE, serial);
            barrier(cmd);
         }
         if (mrg && mk == M_TSCOPY) {
            vkCmdResetQueryPool(cmd, stamps, 0, 1);
            barrier(cmd);
         }
         const uint32_t start = serial;
         for (uint32_t k = 0; k < STEPS; k++) {
            const uint32_t v = ++serial;
            const int cut_mid = many || k % 16 == 5, cut_end = many || k % 16 == 11;

            expect[k] = v;
            if (chain) {
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_chain);
               PUSH(v);
               vkCmdDispatch(cmd, 1, 1, 1);
               barrier(cmd);
               if (cut_mid) CUT();
               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_chain_vs);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_chain_fs);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               continue;
            }
            if (mrg && (mk == M_SELFWAR || mk == M_IMGWAR)) {
               pc.step = BIG - 1;
               for (uint32_t i = 0; i < 3; i++) { /* the value, the pass that samples it, something over it */
                  pc.iters = i == 1 ? iters * 4 : 0;
                  PUSH(i == 2 ? 0xdead : v);
                  if (i == 1 && mk == M_IMGWAR)
                     pass(cmd, out, STEPS, 1, k, 1, 1, g_from_slow);
                  else
                     pass(cmd, big, BIG, DUMMY, i == 1 ? k : BIG - 1, 1, 1, i == 1 ? g_from_slow : g_tex);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  barrier(cmd);
                  if (i == 0 && cut_mid) CUT();
               }
               pc.iters = iters;
               if (cut_end) CUT();
               continue;
            }
            if (mrg && (mk == M_IMGFS || mk == M_IMGFS2 || mk == M_SELF)) {
               const int self = mk == M_SELF;
               VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                  .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};

               pc.step = k;
               PUSH(v);
               pass(cmd, self ? big : strip, self ? BIG : STEPS, self ? DUMMY : 1, k, 1, 1, g_tex);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               if (mk == M_IMGFS)
                  vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                       VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, 1, &b, 0, NULL, 0, NULL);
               else
                  barrier(cmd);
               if (cut_mid) CUT();
               PUSH(v);
               pass(cmd, self ? big : out, self ? BIG : STEPS, self ? DUMMY : 1, self ? BIG - STEPS + k : k, 1, 1, g_from_tex);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && mk >= M_CP) {
               const VkDeviceSize at = 32;
               uint32_t *d = staging + k * X_SIZE / 4;
               VkBufferCopy region = {k * X_SIZE, 0, 64};

               d[0] = 3 * v; d[1] = 3 * v + 1; d[2] = 3 * v + 2;
               d[4] = 3; d[5] = 1; d[6] = 3 * v; d[7] = 0; d[8] = v;
               vkCmdCopyBuffer(cmd, s, x, 1, &region);
               from_copy(cmd);
               dbi[0] = (VkDescriptorBufferInfo){ring, (k + 1) * SLOT - X_SIZE, X_SIZE};
               PUSH(v);
               if (!push)
                  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &ring_sets[k], 0, NULL);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_vs_load);
               vkCmdDraw(cmd, 3, 4, 0, 0);
               dbi[0] = (VkDescriptorBufferInfo){x, 0, X_SIZE};
               PUSH(v);
               if (!push)
                  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, g_use[rd]);
               if (rd == R_VB)
                  vkCmdBindVertexBuffers(cmd, 0, 1, &x, &at);
               if (rd == R_IB) {
                  vkCmdBindIndexBuffer(cmd, x, 0, VK_INDEX_TYPE_UINT32);
                  vkCmdDrawIndexed(cmd, 3, 1, 0, 0, 0);
               } else if (rd == R_IND) {
                  vkCmdDrawIndirect(cmd, x, 16, 1, 16);
               } else {
                  vkCmdDraw(cmd, 3, 1, 0, 0);
               }
               vkCmdEndRenderPass(cmd);
               to_copy(cmd);
               if (cut_mid) CUT();
               continue;
            }
            if (mrg && mk == M_VSRC) {
               const VkDeviceSize own = (k + 1) * SLOT - X_SIZE + 32;
               VkBufferCopy take = {32, own, 4};

               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_vs_store);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               to_copy(cmd);
               if (cut_mid) CUT();
               vkCmdCopyBuffer(cmd, x, ring, 1, &take);
               from_copy(cmd);
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_use[R_VB]);
               vkCmdBindVertexBuffers(cmd, 0, 1, &ring, &own);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && (mk == M_VSLATE || mk == M_VINV)) {
               const VkPipelineStageFlags vs = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                                          copy = VK_PIPELINE_STAGE_TRANSFER_BIT;
               VkBufferCopy region = {k * X_SIZE, 0, 64};
               VkBufferImageCopy to_img = {.bufferOffset = k * X_SIZE + 32,
                  .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
               /* The passes draw to the same targets: that orders fragment work alone. */
               const VkPipelineStageFlags co = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
               VkMemoryBarrier targets = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                  .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                  .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};

               vkCmdPipelineBarrier(cmd, co, co, 0, 1, &targets, 0, NULL, 0, NULL);
               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_tex);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               staging[k * X_SIZE / 4 + 8] = v;
               if (mk == M_VSLATE)
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
               else
                  vkCmdCopyBufferToImage(cmd, s, tex_img, VK_IMAGE_LAYOUT_GENERAL, 1, &to_img);
               stage_barrier(cmd, copy, VK_ACCESS_TRANSFER_WRITE_BIT, vs);
               if (cut_mid) CUT();
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, mk == M_VSLATE ? g_use[R_VSUBO] : g_use_tex);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               stage_barrier(cmd, vs, 0, copy);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && mk == M_TSCOPY) { /* the copy of the next step must not pass the read */
               VkBufferCopy region = {k * X_SIZE, 0, 64};
               VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                  .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT};

               staging[k * X_SIZE / 4 + 8] = v;
               vkCmdCopyBuffer(cmd, s, x, 1, &region);
               barrier(cmd);
               if (cut_mid) CUT();
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_slow);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               vkCmdCopyQueryPoolResults(cmd, stamps, 0, 1, y, 0, 8, VK_QUERY_RESULT_64_BIT);
               vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                    1, &b, 0, NULL, 0, NULL);
               continue;
            }
            if (mrg && (mk == M_CFV || mk == M_VCOL || mk == M_VCV || mk == M_FVCP)) {
               const VkPipelineStageFlags vs = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT,
                                          fs = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                          cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                          ind = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT,
                                          copy = VK_PIPELINE_STAGE_TRANSFER_BIT;
               const VkDeviceSize own = (k + 1) * SLOT - X_SIZE + 32;
               VkBufferCopy region = {k * X_SIZE, 0, 64}, take = {32, own, 4};

               staging[k * X_SIZE / 4 + 8] = v;
               PUSH(v);
               if (mk == M_CFV) {
                  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_write);
                  vkCmdDispatch(cmd, 1, 1, 1);
                  avail_barrier(cmd, cs, VK_ACCESS_SHADER_WRITE_BIT, fs);
                  if (cut_mid) CUT();
                  stage_barrier(cmd, fs, 0, vs);
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_use[R_VSSSBO]);
               } else if (mk == M_VCOL) {
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
                  barrier(cmd);
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_vs_load);
               } else if (mk == M_VCV) {
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
                  barrier(cmd);
                  pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_tex);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  avail_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_use[R_VSUBO]);
               } else {
                  pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_write);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  avail_barrier(cmd, fs, VK_ACCESS_SHADER_WRITE_BIT, ind);
                  if (cut_mid) CUT();
                  VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                     .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
                  vkCmdPipelineBarrier(cmd, ind, copy, 0, 1, &b, 0, NULL, 0, NULL);
                  vkCmdCopyBuffer(cmd, x, ring, 1, &take);
                  barrier(cmd);
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_use[R_VB]);
                  vkCmdBindVertexBuffers(cmd, 0, 1, &ring, &own);
               }
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               if (mk == M_VCOL) { /* the copy of the next step */
                  avail_barrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, copy);
                  if (cut_end) CUT();
                  continue;
               }
               if (mk == M_VCV) {
                  avail_barrier(cmd, vs, 0, cs);
                  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_slow_y);
                  vkCmdDispatch(cmd, 1, 1, 1);
                  stage_barrier(cmd, cs, 0, vs);
                  if (cut_mid) CUT();
                  PUSH(v);
                  pass(cmd, strip, STEPS, 1, 0, 1, 1, g_store);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
               }
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && mk == M_CINV) {
               const VkPipelineStageFlags cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
               const uint32_t poison = cinv_mode == 2 ? v ^ 0x80000000u : 0xdead;

               pc.step = 0;
               for (uint32_t i = 0; i < 2; i++) {
                  PUSH(i ? v : poison);
                  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_tex);
                  vkCmdDispatch(cmd, 1, 1, 1);
                  stage_barrier(cmd, cs, VK_ACCESS_SHADER_WRITE_BIT, cs);
                  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_from_tex);
                  if (args) {
                     const uint32_t idx = 2 * k + i;
                     args[idx] = (VkDispatchIndirectCommand){1, 1, 1};
                     if (cinv_mode == 2 && i && ((k + f) & 1)) {
                        switch ((k + f) % 3) {
                        case 0: args[idx].x = 0; break;
                        case 1: args[idx].y = 0; break;
                        case 2: args[idx].z = 0; break;
                        }
                        expect[k] = poison;
                     }
                     vkCmdDispatchIndirect(cmd, indirect, idx * sizeof(*args));
                  } else {
                     vkCmdDispatch(cmd, 1, 1, 1);
                  }
                  stage_barrier(cmd, cs, VK_ACCESS_SHADER_WRITE_BIT, cs);
               }
               barrier(cmd);
               if (cut_mid) CUT();
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_load);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && (mk == M_VFWAR || mk == M_VFCP)) {
               const VkPipelineStageFlags fs = VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
               VkBufferCopy region = {k * X_SIZE, 0, 64};

               staging[k * X_SIZE / 4 + 8] = v;
               vkCmdCopyBuffer(cmd, s, x, 1, &region);
               barrier(cmd);
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_vs_load);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               stage_barrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, fs);
               if (cut_mid) CUT();
               if (mk == M_VFCP) { /* the copy of the next step */
                  stage_barrier(cmd, fs, 0, VK_PIPELINE_STAGE_TRANSFER_BIT);
                  continue;
               }
               stage_barrier(cmd, fs, 0, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_store);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (mrg && (mk == M_VSWR || mk == M_VSWAR || mk == M_VSCOPY)) {
               VkBufferCopy other = {k * SLOT, k * SLOT, 64};

               if (mk != M_VSWR) {
                  staging[k * X_SIZE / 4 + 8] = v;
                  VkBufferCopy region = {k * X_SIZE, 0, 64};
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
                  from_copy(cmd);
               }
               PUSH(v);
               if (mk == M_VSWR)
                  pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_vs_store);
               else
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_vs_load);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               to_copy(cmd);
               if (cut_mid) CUT();
               if (mk == M_VSCOPY)
                  continue;
               vkCmdCopyBuffer(cmd, ring_s, ring, 1, &other);
               from_copy(cmd);
               if (many) CUT();
               PUSH(v);
               if (mk == M_VSWR)
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_use[R_VSSSBO]);
               else
                  pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_store);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               to_copy(cmd);
               if (cut_end) CUT();
               if (mk == M_VSWR) {
                  /* The next step begins with vertex work. */
                  vkCmdCopyBuffer(cmd, ring_s, ring, 1, &other);
                  from_copy(cmd);
               }
               continue;
            }
            const int copybar = copybar_on && (dvs || mk == M_FS || mk == M_VB || mk == M_RINGVB || mk == M_RINGFS ||
                                               mk == M_FULL);
#define BEFORE_COPY() do { if (copybar) to_copy(cmd); else barrier(cmd); } while (0)
#define AFTER_COPY() do { if (copybar) from_copy(cmd); else barrier(cmd); } while (0)
            if (dvs || mrg) {
               if (dvs) {
                  PUSH(v);
                  pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_tex);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
               }
               const int in_ring = mrg && (mk == M_RINGVB || mk == M_RINGFS);
               const VkDeviceSize place = in_ring ? (k + 1) * SLOT - X_SIZE : 0;
               const int from_img = mrg && (mk == M_IMGCS || mk == M_IMGCS2 || mk == M_IMGTWO || mk == M_EVFLUSH);
               if (from_img) {
                  const VkPipelineStageFlags co = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                             cs = VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
                  VkMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                     .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                     .dstAccessMask = mk == M_IMGCS ? VK_ACCESS_SHADER_READ_BIT : 0};
                  /* evflush: an event set before the pass, whose wait invalidates caches. */
                  VkMemoryBarrier2 b2 = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                     .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_WRITE_BIT,
                     .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                     .dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT};
                  VkDependencyInfo di = {.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1,
                     .pMemoryBarriers = &b2};
                  if (mk == M_EVFLUSH)
                     set_event2(cmd, evs[k], &di);
                  PUSH(v);
                  pass(cmd, strip, STEPS, 1, k, 1, 1, g_tex);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  vkCmdPipelineBarrier(cmd, co, mk == M_IMGTWO || mk == M_EVFLUSH ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : cs, 0,
                                       1, &b, 0, NULL, 0, NULL);
                  if (mk == M_EVFLUSH) {
                     b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                     vkCmdPipelineBarrier(cmd, co, cs, 0, 1, &b, 0, NULL, 0, NULL);
                     wait_events2(cmd, 1, &evs[k], &di);
                  }
                  if (mk == M_IMGCS2) {
                     b.srcAccessMask = 0;
                     b.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
                     vkCmdPipelineBarrier(cmd, cs, cs, 0, 1, &b, 0, NULL, 0, NULL);
                  } else if (mk == M_IMGTWO) {
                     barrier(cmd);
                  }
                  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_from_tex);
                  pc.step = k;
                  PUSH(v);
                  vkCmdDispatch(cmd, 1, 1, 1);
               } else if (mrg && (mk == M_STORE || mk == M_IMG)) {
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, mk == M_STORE ? g_write : g_tex);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  if (mk == M_IMG) {
                     VkBufferImageCopy texel = {.bufferOffset = 32, .imageOffset = {k, 0, 0},
                        .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
                     barrier(cmd);
                     vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_GENERAL, x, 1, &texel);
                  }
               } else if (in_ring) {
                  ring_staging[place / 4 + 8] = v;
                  VkBufferCopy region = {k * SLOT, k * SLOT, SLOT};
                  vkCmdCopyBuffer(cmd, ring_s, ring, 1, &region);
               } else {
                  staging[k * X_SIZE / 4 + 8] = v;
                  VkBufferCopy region = {k * X_SIZE, 0, 64};
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
               }
               AFTER_COPY();
               if (mrg && mk == M_FULL) {
                  for (uint32_t i = 0; i < 6; i++) {
                     VkBufferCopy other = {k * SLOT + i * X_SIZE, k * SLOT + i * X_SIZE, 64};
                     if (copybar)
                        to_copy(cmd);
                     vkCmdCopyBuffer(cmd, ring_s, ring, 1, &other);
                     AFTER_COPY();
                     PUSH(v);
                     pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_plain);
                     vkCmdDraw(cmd, 3, 1, 0, 0);
                     vkCmdEndRenderPass(cmd);
                     if (!copybar)
                        barrier(cmd);
                  }
                  if (cut_mid) CUT();
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_slow);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  BEFORE_COPY();
                  if (cut_end) CUT();
                  continue;
               }
               if (mrg && mk == M_WAR) {
                  PUSH(v);
                  pass(cmd, out, STEPS, 1, k, 1, 1, g_slow);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  stage_barrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
                  stage_barrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT);
                  CUT();
                  staging[k * X_SIZE / 4 + 24] = 0xdead;
                  VkBufferCopy over = {k * X_SIZE + 64, 0, 64};
                  vkCmdCopyBuffer(cmd, s, x, 1, &over);
                  barrier(cmd);
                  continue;
               }
               if (mrg && mk == M_WARFS) {
                  pc.iters = iters * 4;
                  PUSH(v);
                  pass(cmd, big, BIG, DUMMY, k, 1, 1, g_slow);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  barrier(cmd);
                  pc.iters = 0;
                  PUSH(0xdead);
                  pass(cmd, big, BIG, DUMMY, BIG - 1, 1, 1, g_write);
                  vkCmdDraw(cmd, 3, 1, 0, 0);
                  vkCmdEndRenderPass(cmd);
                  pc.iters = iters;
                  barrier(cmd);
                  if (cut_end) CUT();
                  continue;
               }
               if (cut_mid) CUT();
               const VkDeviceSize vb_offset = place + 32;
               if (in_ring)
                  dbi[0] = (VkDescriptorBufferInfo){ring, place, X_SIZE};
               PUSH(v);
               if (in_ring && !push)
                  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &ring_sets[k], 0, NULL);
               pass(cmd, out, STEPS, 1, k, 1, 1, mrg && rd == R_FSUBO ? g_load : g_use[rd]);
               if (rd == R_VB)
                  vkCmdBindVertexBuffers(cmd, 0, 1, in_ring ? &ring : &x, &vb_offset);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               dbi[0] = (VkDescriptorBufferInfo){x, 0, X_SIZE};
               if (in_ring && !push)
                  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, NULL);
               vkCmdEndRenderPass(cmd);
               BEFORE_COPY();
               if (cut_end) CUT();
               continue;
            }
            /* The write. */
            if (war || via || wr == W_COMP) {
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, img ? c_tex : c_write);
               PUSH(v);
               vkCmdDispatch(cmd, 1, 1, 1);
            } else if (wr == W_FRAG) {
               PUSH(v);
               pass(cmd, img ? tex : dummy, DUMMY, DUMMY, 0, 1, 1, img ? g_tex : g_write);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
            } else {
               uint32_t *d = staging + k * X_SIZE / 4;
               d[0] = 3 * v; d[1] = 3 * v + 1; d[2] = 3 * v + 2;
               d[4] = 3; d[5] = 1; d[6] = 3 * v; d[7] = 0; d[8] = v;
               /* ximg: the 64 bytes go through an image of 16 texels first. */
               VkBufferImageCopy up = {.bufferOffset = k * X_SIZE,
                  .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {16, 1, 1}};
               if (wr == W_XIMG)
                  vkCmdCopyBufferToImage(cmd, s, src_img, VK_IMAGE_LAYOUT_GENERAL, 1, &up);
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_slow_y);
               PUSH(v);
               vkCmdDispatch(cmd, 1, 1, 1);
               barrier(cmd);
               VkBufferCopy region = {k * X_SIZE, 0, 64};
               VkBufferImageCopy to_img = {.bufferOffset = k * X_SIZE + 32,
                  .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {1, 1, 1}};
               VkBufferImageCopy down = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
                  .imageExtent = {16, 1, 1}};
               VkImageCopy texel = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .srcOffset = {8, 0, 0},
                  .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {1, 1, 1}};
               if (wr == W_XIMG && img)
                  vkCmdCopyImage(cmd, src_img, VK_IMAGE_LAYOUT_GENERAL, tex2_img, VK_IMAGE_LAYOUT_GENERAL, 1, &texel);
               else if (wr == W_XIMG)
                  vkCmdCopyImageToBuffer(cmd, src_img, VK_IMAGE_LAYOUT_GENERAL, x, 1, &down);
               else if (img)
                  vkCmdCopyBufferToImage(cmd, s, tex_img, VK_IMAGE_LAYOUT_GENERAL, 1, &to_img);
               else if (wr == W_FILL)
                  vkCmdFillBuffer(cmd, x, 0, 64, v);
               else
                  vkCmdCopyBuffer(cmd, s, x, 1, &region);
            }
            if (via) {
               stage_barrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
               if (many) CUT();
               stage_barrier(cmd, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT);
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_load);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (through) {
               stage_barrier(cmd, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_ACCESS_SHADER_WRITE_BIT,
                             VK_PIPELINE_STAGE_VERTEX_SHADER_BIT);
               if (cut_mid) CUT();
               stage_barrier(cmd, VK_PIPELINE_STAGE_VERTEX_SHADER_BIT, 0,
                             VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT);
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, c_load);
               pc.step = k;
               PUSH(v);
               vkCmdDispatch(cmd, 1, 1, 1);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            if (evmode)
               event_step(cmd, evmode, evs[k]);
            else
               barrier(cmd);
            if (cut_mid) CUT();
            /* Something in between that needs none of it. */
            if (k & 1) {
               PUSH(v);
               pass(cmd, dummy, DUMMY, DUMMY, 0, DUMMY, DUMMY, g_plain);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
            }
            if (war) {
               PUSH(v);
               pass(cmd, out, STEPS, 1, k, 1, 1, g_slow);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_store);
               vkCmdDraw(cmd, 3, 1, 0, 0);
               vkCmdEndRenderPass(cmd);
               barrier(cmd);
               if (cut_end) CUT();
               continue;
            }
            /* The read. */
            const VkDeviceSize vb_offset = 32;
            PUSH(v);
            pass(cmd, out, STEPS, 1, k, 1, 1, img ? g_use_tex : g_use[rd]);
            if (rd == R_VB && !img)
               vkCmdBindVertexBuffers(cmd, 0, 1, &x, &vb_offset);
            if (rd == R_IB && !img) {
               vkCmdBindIndexBuffer(cmd, x, 0, VK_INDEX_TYPE_UINT32);
               vkCmdDrawIndexed(cmd, 3, 1, 0, 0, 0);
            } else if (rd == R_IND && !img) {
               vkCmdDrawIndirect(cmd, x, 16, 1, 16);
            } else {
               vkCmdDraw(cmd, 3, 1, 0, 0);
            }
            vkCmdEndRenderPass(cmd);
            barrier(cmd);
            if (cut_end) CUT();
         }
         /* Not every case ends with a barrier that covers what is read back. */
         if (mrg)
            barrier(cmd);
         VkBufferImageCopy copy = {.bufferOffset = X_SIZE, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageOffset = {mrg && mk == M_SELF ? BIG - STEPS : 0, 0, 0}, .imageExtent = {STEPS, 1, 1}};
         VkBufferCopy xcopy = {0, 0, X_SIZE};
         vkCmdCopyImageToBuffer(cmd, mrg && (mk == M_WARFS || mk == M_SELF || mk == M_SELFWAR) ? big_img : out_img, VK_IMAGE_LAYOUT_GENERAL, r, 1,
                                &copy);
         vkCmdCopyBuffer(cmd, x, r, 1, &xcopy);
         xcopy.dstOffset = X_SIZE + STEPS * 4;
         vkCmdCopyBuffer(cmd, y, r, 1, &xcopy);
         barrier(cmd);
         for (uint32_t k = 0; evmode == 3 && k < STEPS; k++)
            reset_event2(cmd, evs[k], VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT);
         CHECK(vkEndCommandBuffer(cmd));
         VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = cur + 1,
            .pCommandBuffers = cmds};
         CHECK(vkResetFences(device, 1, &fence));
         const uint64_t submit_start = time_cinv ? now_ns() : 0;
         for (uint32_t i = 0; many == 2 && i < cur; i++) {
            si.commandBufferCount = 1;
            CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
            si.pCommandBuffers++;
         }
         CHECK(vkQueueSubmit(queue, 1, &si, fence));
         CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 20ull * 1000 * 1000 * 1000));
         if (time_cinv)
            printf("VTDEP_CINV frame=%u mode=%d samples=%u submit_wait_us=%.3f\n",
                   f, cinv_mode, 2 * STEPS, (now_ns() - submit_start) / 1000.0);
         for (uint32_t k = 0; ((evmode && evmode != 3) || (mrg && mk == M_EVFLUSH)) && k < STEPS; k++)
            CHECK(vkResetEvent(device, evs[k]));
         if (chain) {
            if (readback[8] != start + 3 * STEPS) {
               if (!bad) { got0 = readback[8]; want0 = start + 3 * STEPS; }
               bad++;
            }
            serial = start + 3 * STEPS;
            continue;
         }
         for (uint32_t k = 0; k < STEPS; k++) {
            const uint32_t got = readback[X_SIZE / 4 + (through ? STEPS + 32 : 0) + k];
            if (got != expect[k]) {
               if (!bad) { got0 = got; want0 = expect[k]; }
               if (only >= 0)
                  printf("frame %u step %u got=%u want=%u\n", f, k, got, expect[k]);
               bad++;
            }
         }
      }
      printf("%s%s%s bad=%u/%u", war ? "war" : chain ? "chain" : via ? "via" : through ? "through" : dvs ? "dvs" :
             mrg ? "mrg" : wname[wr], war || chain || via || through ? "" : "-",
             war || chain || via || through ? "" : img ? "tex" : mrg ? mname[mk] : rname[rd], bad,
             chain ? frames : frames * STEPS);
      if (bad)
         printf(" got=%u want=%u", got0, want0);
      printf("\n");
      total_bad += bad;
   }

   /* host */
   uint32_t host_bad = 0, host_got = 0, host_want = 0;
   pc.iters = iters * 4;
   for (uint32_t f = 0; only < 0 && f < frames * STEPS; f++) {
      const uint32_t v = ++serial;
      VkCommandBuffer cmd;
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1};

      OPEN(0);
      barrier(cmd);
      PUSH(v);
      pass(cmd, dummy, DUMMY, DUMMY, 0, 1, 1, g_slow_host);
      vkCmdDraw(cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(cmd);
      CHECK(vkEndCommandBuffer(cmd));
      OPEN(1);
      barrier(cmd);
      PUSH(v);
      pass(cmd, out, STEPS, 1, 0, 1, 1, g_host);
      vkCmdDraw(cmd, 3, 1, 0, 0);
      vkCmdEndRenderPass(cmd);
      barrier(cmd);
      VkBufferImageCopy copy = {.bufferOffset = X_SIZE, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {STEPS, 1, 1}};
      vkCmdCopyImageToBuffer(cmd, out_img, VK_IMAGE_LAYOUT_GENERAL, r, 1, &copy);
      barrier(cmd);
      CHECK(vkEndCommandBuffer(cmd));
      si.pCommandBuffers = &cmds[0];
      CHECK(vkResetFences(device, 1, &fence));
      CHECK(vkQueueSubmit(queue, 1, &si, VK_NULL_HANDLE));
      usleep(400);
      host[1] = v;
      si.pCommandBuffers = &cmds[1];
      CHECK(vkQueueSubmit(queue, 1, &si, fence));
      CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, 20ull * 1000 * 1000 * 1000));
      if (readback[X_SIZE / 4] != v) {
         if (!host_bad) { host_got = readback[X_SIZE / 4]; host_want = v; }
         host_bad++;
      }
   }
   printf("host bad=%u/%u", host_bad, frames * STEPS);
   if (host_bad)
      printf(" got=%u want=%u", host_got, host_want);
   printf("\n");
   total_bad += host_bad;
   printf("VTDEP_RESULT bad=%u\n", total_bad);
   return total_bad != 0;
}
