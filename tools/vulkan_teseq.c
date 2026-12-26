/* Checks that a colour target stays correct across many render passes when the driver uses
 * transaction elimination (a CRC per tile, used to skip writes of unchanged tiles) together with
 * "preload only the tiles that have geometry". The failure this looks for: a tile that is not
 * preloaded, or whose CRC wrongly says "unchanged", keeps stale or cleared data, so the same
 * sequence of commands gives a different image than the CPU expects, or a different image on the
 * second round than on the first.
 *
 * usage: vulkan_teseq <driver.so> <w> <h> [format]
 *   format is a VkFormat number, default 97 (R16G16B16A16_SFLOAT). Formats 37 (R8G8B8A8_UNORM)
 *   and 101 (R32G32_UINT) have CPU references. w and h must be at least 32.
 * Environment:
 *   TESEQ_ROUNDS=n   repeat the whole step list n times (default 2)
 *   TESEQ_FETCH=0    skip the extra usampler2D readback for format 101
 *   TESEQ_DIAG=1     report the first mismatching texel and error bounds on stderr
 *   TESEQ_DEPTH=1    add a D32_SFLOAT depth attachment: cleared to 1.0 on CLEAR passes, loaded on
 *                    LOAD passes, always stored; depth test LESS_OR_EQUAL with depth write on. The
 *                    built-in vertex shader emits z = 0, so the test never rejects anything.
 *
 * One colour image w x h (COLOR_ATTACHMENT | TRANSFER_SRC | TRANSFER_DST | SAMPLED), two render
 * passes over the same framebuffer (colour loadOp CLEAR and LOAD, both storeOp STORE), dynamic
 * viewport (always the full target) and dynamic scissor. The fragment shader writes an integer
 * pattern of gl_FragCoord (fixtures/teseq.frag, push constants a b c d e):
 *   A = 3 5 7 11 40, B = 7 2 90 23 130, C = 1 9 33 77 220.
 * R1 = x w/4+5, y h/4+3, w/3 by h/3; R2 = x w/2-9, y h/3+1, w/3+7 by h/2-11 (not aligned to
 * 16/32/64 px). Each step is one command buffer, ended by a copy of the image to a host buffer:
 *    0 CLEAR (0.25,0.5,0.75,1), full A          9 CLEAR (0.25,0.5,0.75,1), full A
 *    1 LOAD, scissor R1, B                     10 LOAD, full A
 *    2 LOAD, scissor R1, B (again)             11 LOAD, full B
 *    3 LOAD, scissor R2, C                     12 LOAD, full A
 *    4 CLEAR (0,0,0,0), scissor R1, B          13 vkCmdClearColorImage (1,0,0,1), LOAD, R1, A
 *    5 CLEAR (0,0,0,0), no draw                14 LOAD, full A
 *    6 CLEAR (0.25,0.5,0.75,1), no draw        15 LOAD with renderArea R2, scissor R2, B
 *    7 LOAD, no draw                           16 LOAD, full A
 *    8 LOAD, scissor R2, A                     17 one command buffer, three render passes:
 *                                                 CLEAR + full A; LOAD + R1 B; LOAD + R2 C
 * Prints TESEQ round=<r> step=<n> <name> hash=<FNV-1a 64 of the readback> [bad=<n>] per step,
 * then TESEQ_SELF (steps that must match: 9, 10, 12, 14, 16 with 0; 2 with 1; 7 with 6; 17 with 3;
 * every step with the same step of round 0), TESEQ_REF (formats 37 and 101: CPU copy of the expected
 * image compared after every step; bad = number of differing bytes) and TESEQ_DONE.
 * Exit code 0 only if every check that ran passed.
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

#include "ird_spv.h"
#include "teseq_spv.h"
#include "teseq_uint_spv.h"
#include "teseq_fetch_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

#define MAX_STEPS 18
#define MAX_ROUNDS 64

struct rect { int32_t x, y, w, h; };

struct pass {
   int clear;       /* colour loadOp CLEAR (else LOAD) */
   float color[4];  /* clear colour */
   int area;        /* renderArea: 0 full target, 2 = R2 */
   int scissor;     /* 0 full, 1 = R1, 2 = R2 */
   int pattern;     /* 0 A, 1 B, 2 C, -1 no draw */
};

struct step {
   const char *name;
   const float *pre_clear; /* vkCmdClearColorImage before the passes */
   int n_pass;
   struct pass pass[3];
};

static const int patterns[3][5] = {{3, 5, 7, 11, 40}, {7, 2, 90, 23, 130}, {1, 9, 33, 77, 220}};

static const float c_grey[4] = {0.25f, 0.5f, 0.75f, 1.0f};
static const float c_zero[4] = {0, 0, 0, 0};
static const float c_red[4] = {1, 0, 0, 1};

#define CLR(c) .clear = 1, .color = {(c)[0], (c)[1], (c)[2], (c)[3]}
#define LD .clear = 0

static const struct step steps[MAX_STEPS] = {
   {"clear+A", NULL, 1, {{CLR(c_grey), 0, 0, 0}}},
   {"load R1 B", NULL, 1, {{LD, .scissor = 1, .pattern = 1}}},
   {"load R1 B again", NULL, 1, {{LD, .scissor = 1, .pattern = 1}}},
   {"load R2 C", NULL, 1, {{LD, .scissor = 2, .pattern = 2}}},
   {"clear0 R1 B", NULL, 1, {{CLR(c_zero), .scissor = 1, .pattern = 1}}},
   {"clear0 nodraw", NULL, 1, {{CLR(c_zero), .pattern = -1}}},
   {"clear grey nodraw", NULL, 1, {{CLR(c_grey), .pattern = -1}}},
   {"load nodraw", NULL, 1, {{LD, .pattern = -1}}},
   {"load R2 A", NULL, 1, {{LD, .scissor = 2, .pattern = 0}}},
   {"clear grey+A", NULL, 1, {{CLR(c_grey), 0, 0, 0}}},
   {"load A", NULL, 1, {{LD, .pattern = 0}}},
   {"load B", NULL, 1, {{LD, .pattern = 1}}},
   {"load A", NULL, 1, {{LD, .pattern = 0}}},
   {"cmdclear red, load R1 A", c_red, 1, {{LD, .scissor = 1, .pattern = 0}}},
   {"load A", NULL, 1, {{LD, .pattern = 0}}},
   {"load area R2 B", NULL, 1, {{LD, .area = 2, .scissor = 2, .pattern = 1}}},
   {"load A", NULL, 1, {{LD, .pattern = 0}}},
   {"three passes", NULL, 3, {{CLR(c_grey), 0, 0, 0}, {LD, .scissor = 1, .pattern = 1},
                              {LD, .scissor = 2, .pattern = 2}}},
};

static uint32_t
memory_type(const VkPhysicalDeviceMemoryProperties *mp, uint32_t bits, VkMemoryPropertyFlags want)
{
   for (uint32_t t = 0; t < mp->memoryTypeCount; t++)
      if ((bits & (1u << t)) && (mp->memoryTypes[t].propertyFlags & want) == want)
         return t;
   return 0;
}

static uint32_t
bytes_per_texel(VkFormat f)
{
   switch (f) {
   case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT: return 4;
   case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT:
   case VK_FORMAT_R32G32_UINT: return 8;
   case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
   default: return 0;
   }
}

static struct rect
get_rect(int which, int32_t w, int32_t h)
{
   struct rect r = {0, 0, w, h};
   if (which == 1)
      r = (struct rect){w / 4 + 5, h / 4 + 3, w / 3, h / 3};
   else if (which == 2)
      r = (struct rect){w / 2 - 9, h / 3 + 1, w / 3 + 7, h / 2 - 11};
   if (r.x < 0) r.x = 0;
   if (r.y < 0) r.y = 0;
   if (r.x + r.w > w) r.w = w - r.x;
   if (r.y + r.h > h) r.h = h - r.y;
   return r;
}

static void
ref_draw(uint8_t *img, int32_t w, struct rect r, int pattern, int rg_uint)
{
   const int *k = patterns[pattern];
   for (int32_t y = r.y; y < r.y + r.h; y++)
      for (int32_t x = r.x; x < r.x + r.w; x++) {
         if (rg_uint) {
            uint32_t *p = (uint32_t *)img + 2 * ((size_t)y * w + x);
            p[0] = ((uint32_t)x * k[0] + (uint32_t)y * k[1] + k[2]) * 0x9e3779b1u;
            p[1] = (((uint32_t)x + k[3]) ^ (y * 65537u + k[4])) * 0x85ebca6bu;
            continue;
         }
         uint8_t *p = img + 4 * ((size_t)y * w + x);
         p[0] = (uint8_t)((x * k[0] + y * k[1] + k[2]) & 255);
         p[1] = (uint8_t)((x ^ y ^ k[3]) & 255);
         p[2] = (uint8_t)(k[4] & 255);
         p[3] = 255;
      }
}

static VkClearColorValue
clear_color(const float *c, int rg_uint)
{
   VkClearColorValue value = {0};
   if (rg_uint) {
      value.uint32[0] = c[0] == 1.0f ? 0xffffffffu : c[0] ? 0x81234567u : 0;
      value.uint32[1] = c[1] ? 0xfedcba98u : 0;
   } else {
      memcpy(value.float32, c, sizeof(value.float32));
   }
   return value;
}

static void
ref_clear(uint8_t *img, int32_t w, int32_t h, VkClearColorValue value, int rg_uint)
{
   if (rg_uint) {
      for (size_t i = 0; i < (size_t)w * h; i++)
         memcpy(img + 8 * i, value.uint32, 8);
      return;
   }
   uint8_t px[4];
   for (int i = 0; i < 4; i++)
      px[i] = (uint8_t)(value.float32[i] * 255.0f + 0.5f);
   for (size_t i = 0; i < (size_t)w * h; i++)
      memcpy(img + 4 * i, px, 4);
}

static void
report_diff(const char *path, unsigned round, int step, const uint8_t *got, const uint8_t *ref,
            int32_t w, int32_t h, uint32_t bpt)
{
   int32_t xmin = w, ymin = h, xmax = -1, ymax = -1;
   uint32_t count = 0, right = 0, bottom = 0, interior = 0;
   for (int32_t y = 0; y < h; y++) {
      for (int32_t x = 0; x < w; x++) {
         size_t off = ((size_t)y * w + x) * bpt;
         if (!memcmp(got + off, ref + off, bpt)) continue;
         if (!count) {
            fprintf(stderr, "TESEQ_DIFF round=%u step=%d path=%s first=%d,%d got=", round, step, path, x, y);
            for (uint32_t i = 0; i < bpt; i++) fprintf(stderr, "%02x", got[off + i]);
            fprintf(stderr, " expected=");
            for (uint32_t i = 0; i < bpt; i++) fprintf(stderr, "%02x", ref[off + i]);
         }
         count++;
         right += x == w - 1;
         bottom += y == h - 1;
         interior += x > 0 && x < w - 1 && y > 0 && y < h - 1;
         if (x < xmin) xmin = x;
         if (x > xmax) xmax = x;
         if (y < ymin) ymin = y;
         if (y > ymax) ymax = y;
      }
   }
   if (count)
      fprintf(stderr, " pixels=%u bbox=%d,%d-%d,%d right=%u bottom=%u interior=%u\n",
              count, xmin, ymin, xmax, ymax, right, bottom, interior);
}

int
main(int argc, char **argv)
{
   setbuf(stdout, NULL);
   if (argc < 4) {
      fprintf(stderr, "usage: %s driver.so w h [format]\n", argv[0]);
      return 2;
   }
   int32_t w = (int32_t)strtol(argv[2], NULL, 10), h = (int32_t)strtol(argv[3], NULL, 10);
   VkFormat format = argc > 4 ? (VkFormat)strtoul(argv[4], NULL, 10) : VK_FORMAT_R16G16B16A16_SFLOAT;
   uint32_t rounds = getenv("TESEQ_ROUNDS") ? strtoul(getenv("TESEQ_ROUNDS"), NULL, 10) : 2;
   const int depth = getenv("TESEQ_DEPTH") && atoi(getenv("TESEQ_DEPTH")) != 0;
   if (w < 32 || h < 32) { fprintf(stderr, "w and h must be at least 32\n"); return 2; }
   if (rounds < 1) rounds = 1;
   if (rounds > MAX_ROUNDS) rounds = MAX_ROUNDS;
   const uint32_t bpt = bytes_per_texel(format);
   if (!bpt) { fprintf(stderr, "format %d unsupported\n", format); return 2; }
   const int rg_uint = format == VK_FORMAT_R32G32_UINT;
   const int have_ref = format == VK_FORMAT_R8G8B8A8_UNORM || rg_uint;
   const int fetch = rg_uint && (!getenv("TESEQ_FETCH") || atoi(getenv("TESEQ_FETCH")));
   const int diag = getenv("TESEQ_DIAG") && atoi(getenv("TESEQ_DIAG"));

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
      .pApplicationName = "g2_teseq", .apiVersion = VK_API_VERSION_1_1};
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
   DLOAD(vkCreateImageView); DLOAD(vkCreateShaderModule); DLOAD(vkCreatePipelineLayout);
   DLOAD(vkCreateGraphicsPipelines); DLOAD(vkCreateRenderPass); DLOAD(vkCreateFramebuffer);
   DLOAD(vkCreateCommandPool); DLOAD(vkAllocateCommandBuffers);
   DLOAD(vkBeginCommandBuffer); DLOAD(vkEndCommandBuffer); DLOAD(vkCmdBindPipeline);
   DLOAD(vkCmdPushConstants); DLOAD(vkCmdBeginRenderPass);
   DLOAD(vkCmdEndRenderPass); DLOAD(vkCmdDraw); DLOAD(vkCmdSetViewport); DLOAD(vkCmdSetScissor);
   DLOAD(vkCmdPipelineBarrier); DLOAD(vkCmdCopyImageToBuffer); DLOAD(vkCmdClearColorImage);
   DLOAD(vkCreateFence); DLOAD(vkResetFences); DLOAD(vkQueueSubmit); DLOAD(vkWaitForFences);
   DLOAD(vkCmdBindDescriptorSets); DLOAD(vkCmdDispatch);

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
#define IMAGE(img, view, fmt, iw, ih, use, aspect) do { \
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
         .subresourceRange = {(aspect), 0, 1, 0, 1}}; \
      CHECK(vkCreateImageView(device, &vi_, NULL, &view)); } while (0)

   const VkImageSubresourceRange color_range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
   VkImage image, depth_image = VK_NULL_HANDLE;
   VkImageView views[2];
   IMAGE(image, views[0], format, (uint32_t)w, (uint32_t)h,
         VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
         VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
   if (depth)
      IMAGE(depth_image, views[1], VK_FORMAT_D32_SFLOAT, (uint32_t)w, (uint32_t)h,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT);
   const uint32_t n_att = depth ? 2 : 1;

   /* Two compatible render passes: colour (and depth) CLEAR, and LOAD. Both keep the images in
    * the attachment layouts before and after; the copy moves the colour image by barriers. */
   VkRenderPass rps[2]; /* [0] clear, [1] load */
   for (int i = 0; i < 2; i++) {
      const VkAttachmentLoadOp op = i ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
      VkAttachmentDescription att[2] = {
         {.format = format, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = op,
          .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL},
         {.format = VK_FORMAT_D32_SFLOAT, .samples = VK_SAMPLE_COUNT_1_BIT, .loadOp = op,
          .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
          .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
          .initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
          .finalLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL}};
      VkAttachmentReference color_ref = {0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
      VkAttachmentReference depth_ref = {1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL};
      VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
         .colorAttachmentCount = 1, .pColorAttachments = &color_ref,
         .pDepthStencilAttachment = depth ? &depth_ref : NULL};
      VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
         .attachmentCount = n_att, .pAttachments = att, .subpassCount = 1, .pSubpasses = &sub};
      CHECK(vkCreateRenderPass(device, &rpi, NULL, &rps[i]));
   }
   VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = rps[0], .attachmentCount = n_att, .pAttachments = views,
      .width = (uint32_t)w, .height = (uint32_t)h, .layers = 1};
   VkFramebuffer fb;
   CHECK(vkCreateFramebuffer(device, &fi, NULL, &fb));

   /* Pipeline: built-in full-screen triangle (z = 0) and the pattern shader. */
   VkPushConstantRange pcr = {VK_SHADER_STAGE_FRAGMENT_BIT, 0, 5 * sizeof(int32_t)};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .pushConstantRangeCount = 1, .pPushConstantRanges = &pcr};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkShaderModuleCreateInfo vmi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = sizeof(ird_vert_spv), .pCode = ird_vert_spv};
   VkShaderModuleCreateInfo fmi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
      .codeSize = rg_uint ? sizeof(teseq_uint_spv) : sizeof(teseq_frag_spv),
      .pCode = rg_uint ? teseq_uint_spv : teseq_frag_spv};
   VkShaderModule vs, fs;
   CHECK(vkCreateShaderModule(device, &vmi, NULL, &vs));
   CHECK(vkCreateShaderModule(device, &fmi, NULL, &fs));
   VkPipelineShaderStageCreateInfo stages[2] = {
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = "main"}};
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
   VkPipelineDepthStencilStateCreateInfo dss = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
      .depthCompareOp = VK_COMPARE_OP_LESS_OR_EQUAL, .maxDepthBounds = 1.0f};
   VkPipelineColorBlendAttachmentState cba = {.colorWriteMask = 0xf};
   VkPipelineColorBlendStateCreateInfo cbs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = 1, .pAttachments = &cba};
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vis,
      .pInputAssemblyState = &ias, .pViewportState = &vps, .pRasterizationState = &rs,
      .pMultisampleState = &ms, .pDepthStencilState = depth ? &dss : NULL, .pColorBlendState = &cbs,
      .pDynamicState = &ds, .layout = layout, .renderPass = rps[0]};
   VkPipeline pipeline;
   CHECK(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &gpi, NULL, &pipeline));

   VkCommandPoolCreateInfo cpi = {.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
      .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT};
   VkCommandPool cp;
   CHECK(vkCreateCommandPool(device, &cpi, NULL, &cp));
   VkCommandBufferAllocateInfo cbai = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
      .commandPool = cp, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
   VkCommandBuffer cmd;
   CHECK(vkAllocateCommandBuffers(device, &cbai, &cmd));
   VkCommandBufferBeginInfo cbbi = {.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
      .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
   VkQueue queue;
   vkGetDeviceQueue(device, 0, 0, &queue);
   VkFenceCreateInfo fci = {.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
   VkFence fence;
   CHECK(vkCreateFence(device, &fci, NULL, &fence));

   const VkDeviceSize bytes = (VkDeviceSize)w * h * bpt;
   BUFFER(readback, pixels, bytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   VkPipeline fetch_pipe = VK_NULL_HANDLE;
   VkPipelineLayout fetch_layout = VK_NULL_HANDLE;
   VkDescriptorSet fetch_set = VK_NULL_HANDLE;
   uint8_t *fetched = NULL;
   if (fetch) {
      DLOAD(vkCreateDescriptorSetLayout); DLOAD(vkCreateDescriptorPool);
      DLOAD(vkAllocateDescriptorSets); DLOAD(vkUpdateDescriptorSets);
      DLOAD(vkCreateSampler); DLOAD(vkCreateComputePipelines);
      if (bytes > props.limits.maxStorageBufferRange) {
         fprintf(stderr, "fetch output exceeds maxStorageBufferRange\n");
         return 2;
      }
      BUFFER(output, mapped, bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
      fetched = mapped;
      VkDescriptorSetLayoutBinding bindings[] = {
         {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL},
         {1, VK_DESCRIPTOR_TYPE_STORAGE_BUFFER, 1, VK_SHADER_STAGE_COMPUTE_BIT, NULL}};
      VkDescriptorSetLayoutCreateInfo dli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = 2, .pBindings = bindings};
      VkDescriptorSetLayout dl;
      CHECK(vkCreateDescriptorSetLayout(device, &dli, NULL, &dl));
      VkDescriptorPoolSize sizes[] = {{bindings[0].descriptorType, 1}, {bindings[1].descriptorType, 1}};
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .maxSets = 1, .poolSizeCount = 2, .pPoolSizes = sizes};
      VkDescriptorPool pool;
      CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
      VkDescriptorSetAllocateInfo sai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
         .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dl};
      CHECK(vkAllocateDescriptorSets(device, &sai, &fetch_set));
      VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
         .borderColor = VK_BORDER_COLOR_INT_TRANSPARENT_BLACK};
      VkSampler sampler;
      CHECK(vkCreateSampler(device, &sci, NULL, &sampler));
      VkDescriptorImageInfo src = {sampler, views[0], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      VkDescriptorBufferInfo dst = {output, 0, bytes};
      VkWriteDescriptorSet writes[] = {
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = fetch_set,
          .dstBinding = 0, .descriptorCount = 1, .descriptorType = bindings[0].descriptorType, .pImageInfo = &src},
         {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = fetch_set,
          .dstBinding = 1, .descriptorCount = 1, .descriptorType = bindings[1].descriptorType, .pBufferInfo = &dst}};
      vkUpdateDescriptorSets(device, 2, writes, 0, NULL);
      VkPipelineLayoutCreateInfo fli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
         .setLayoutCount = 1, .pSetLayouts = &dl};
      CHECK(vkCreatePipelineLayout(device, &fli, NULL, &fetch_layout));
      VkShaderModuleCreateInfo cmi = {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
         .codeSize = sizeof(teseq_fetch_spv), .pCode = teseq_fetch_spv};
      VkShaderModule cs;
      CHECK(vkCreateShaderModule(device, &cmi, NULL, &cs));
      VkComputePipelineCreateInfo ci = {.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO,
         .stage = {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
                   .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = cs, .pName = "main"},
         .layout = fetch_layout};
      CHECK(vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &ci, NULL, &fetch_pipe));
   }

   /* Setup: both images into their attachment layouts. */
   CHECK(vkBeginCommandBuffer(cmd, &cbbi));
   {
      VkImageMemoryBarrier b[2] = {
         {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = image, .subresourceRange = color_range},
         {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
          .dstAccessMask = VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                           VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
          .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = depth_image, .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}}};
      vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                           VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
                           VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT |
                           VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT,
                           0, 0, NULL, 0, NULL, n_att, b);
   }
   CHECK(vkEndCommandBuffer(cmd));
   {
      VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
         .pCommandBuffers = &cmd};
      CHECK(vkQueueSubmit(queue, 1, &si, fence));
      CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(60000000000)));
      CHECK(vkResetFences(device, 1, &fence));
   }

   const VkPipelineStageFlags attach_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT |
      VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT;
   const VkAccessFlags attach_access = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT |
      VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
      VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
   uint8_t *ref = have_ref ? calloc(1, bytes) : NULL;
   uint64_t hashes[MAX_ROUNDS][MAX_STEPS];
   if (have_ref && !ref) return 1;
   uint64_t ref_bad_total = 0, fetch_bad_total = 0;

   for (uint32_t round = 0; round < rounds; round++) {
      for (int s = 0; s < MAX_STEPS; s++) {
         const struct step *st = &steps[s];
         CHECK(vkBeginCommandBuffer(cmd, &cbbi));
         if (st->pre_clear) {
            /* Clear outside a render pass: attachment layout -> TRANSFER_DST -> back. */
            VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
               .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
               .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = image, .subresourceRange = color_range};
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
            VkClearColorValue cv = clear_color(st->pre_clear, rg_uint);
            vkCmdClearColorImage(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &color_range);
            b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
            b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
            if (ref) ref_clear(ref, w, h, cv, rg_uint);
         }
         for (int p = 0; p < st->n_pass; p++) {
            const struct pass *ps = &st->pass[p];
            if (p > 0) {
               /* Later passes read what the earlier one wrote (LOAD). */
               VkMemoryBarrier mb = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                  .srcAccessMask = attach_access, .dstAccessMask = attach_access};
               vkCmdPipelineBarrier(cmd, attach_stages, attach_stages, 0, 1, &mb, 0, NULL, 0, NULL);
            }
            struct rect area = get_rect(ps->area, w, h), sc = get_rect(ps->scissor, w, h);
            VkClearValue clears[2];
            memset(clears, 0, sizeof(clears));
            clears[0].color = clear_color(ps->color, rg_uint);
            clears[1].depthStencil.depth = 1.0f;
            VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
               .renderPass = rps[ps->clear ? 0 : 1], .framebuffer = fb,
               .renderArea = {{area.x, area.y}, {(uint32_t)area.w, (uint32_t)area.h}},
               .clearValueCount = ps->clear ? n_att : 0, .pClearValues = clears};
            vkCmdBeginRenderPass(cmd, &rbi, VK_SUBPASS_CONTENTS_INLINE);
            if (ps->pattern >= 0) {
               VkViewport vp = {0, 0, (float)w, (float)h, 0, 1};
               VkRect2D vsc = {{sc.x, sc.y}, {(uint32_t)sc.w, (uint32_t)sc.h}};
               vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
               vkCmdSetViewport(cmd, 0, 1, &vp);
               vkCmdSetScissor(cmd, 0, 1, &vsc);
               vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(patterns[0]),
                                  patterns[ps->pattern]);
               vkCmdDraw(cmd, 3, 1, 0, 0);
            }
            vkCmdEndRenderPass(cmd);
            if (ref) {
               if (ps->clear) ref_clear(ref, w, h, clears[0].color, rg_uint);
               if (ps->pattern >= 0) ref_draw(ref, w, sc, ps->pattern, rg_uint);
            }
         }
         /* Copy to the host buffer: attachment layout -> TRANSFER_SRC -> back. */
         VkImageMemoryBarrier b = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image, .subresourceRange = color_range};
         VkPipelineStageFlags src_stages = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
         if (fetch) {
            VkImageMemoryBarrier sample = b;
            sample.dstAccessMask = VK_ACCESS_SHADER_READ_BIT;
            sample.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmd, src_stages, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &sample);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fetch_pipe);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fetch_layout,
                                    0, 1, &fetch_set, 0, NULL);
            vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
            b.oldLayout = sample.newLayout;
            b.srcAccessMask |= VK_ACCESS_SHADER_READ_BIT;
            src_stages |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
         }
         vkCmdPipelineBarrier(cmd, src_stages,
                              VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, NULL, 0, NULL, 1, &b);
         VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .imageExtent = {(uint32_t)w, (uint32_t)h, 1}};
         vkCmdCopyImageToBuffer(cmd, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, readback, 1, &region);
         b.srcAccessMask = 0;
         b.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
         b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
         b.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
         vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
         VkMemoryBarrier to_host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
         VkPipelineStageFlags host_src = VK_PIPELINE_STAGE_TRANSFER_BIT;
         if (fetch) {
            host_src |= VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT;
            to_host.srcAccessMask |= VK_ACCESS_SHADER_WRITE_BIT;
         }
         vkCmdPipelineBarrier(cmd, host_src, VK_PIPELINE_STAGE_HOST_BIT,
                              0, 1, &to_host, 0, NULL, 0, NULL);
         CHECK(vkEndCommandBuffer(cmd));
         VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
            .pCommandBuffers = &cmd};
         CHECK(vkQueueSubmit(queue, 1, &si, fence));
         CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(60000000000)));
         CHECK(vkResetFences(device, 1, &fence));

         uint64_t hash = UINT64_C(0xcbf29ce484222325);
         for (VkDeviceSize i = 0; i < bytes; i++)
            hash = (hash ^ pixels[i]) * UINT64_C(0x100000001b3);
         hashes[round][s] = hash;
         uint32_t bad = 0, fetch_bad = 0;
         printf("TESEQ round=%u step=%d %s hash=%016llx", round, s, st->name, (unsigned long long)hash);
         if (ref) {
            for (VkDeviceSize i = 0; i < bytes; i++)
               bad += pixels[i] != ref[i];
            ref_bad_total += bad;
            printf(" bad=%u", bad);
            if (fetch) {
               for (VkDeviceSize i = 0; i < bytes; i++)
                  fetch_bad += fetched[i] != ref[i];
               fetch_bad_total += fetch_bad;
               printf(" fetch_bad=%u", fetch_bad);
            }
         }
         printf("\n");
         if (diag && bad) report_diff("copy", round, s, pixels, ref, w, h, bpt);
         if (diag && fetch_bad) report_diff("fetch", round, s, fetched, ref, w, h, bpt);
      }
   }

   /* Self-consistency: steps that must give the same image, and every round equal to round 0. */
   static const int same[][2] = {{9, 0}, {10, 0}, {12, 0}, {14, 0}, {16, 0}, {2, 1}, {7, 6}, {17, 3}};
   char fail[1024] = "";
   size_t len = 0;
   for (uint32_t r = 0; r < rounds; r++) {
      for (size_t i = 0; i < sizeof(same) / sizeof(same[0]); i++)
         if (hashes[r][same[i][0]] != hashes[r][same[i][1]] && len < sizeof(fail) - 40)
            len += snprintf(fail + len, sizeof(fail) - len, " r%u:h%d!=h%d", r, same[i][0], same[i][1]);
      for (int s = 0; s < MAX_STEPS && r > 0; s++)
         if (hashes[r][s] != hashes[0][s] && len < sizeof(fail) - 40)
            len += snprintf(fail + len, sizeof(fail) - len, " r%u:step%d!=round0", r, s);
   }
   if (len) printf("TESEQ_SELF FAIL%s\n", fail);
   else printf("TESEQ_SELF ok\n");
   if (!have_ref) printf("TESEQ_REF skipped\n");
   else if (ref_bad_total) printf("TESEQ_REF FAIL\n");
   else printf("TESEQ_REF ok\n");
   if (fetch) printf("TESEQ_FETCH %s\n", fetch_bad_total ? "FAIL" : "ok");
   printf("TESEQ_DONE dev=%s %dx%d format=%d depth=%d rounds=%u\n", props.deviceName, w, h, format,
          depth, rounds);
   return len || ref_bad_total || fetch_bad_total ? 1 : 0;
}
