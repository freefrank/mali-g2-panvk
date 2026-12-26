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
 *   gl_FragCoord (no varyings) unless paired with a matching vertex shader.
 *   Compute defaults: storage images are w x h, the first one is hashed, and each pass
 *   dispatches ceil(w / local x) by ceil(h / local y) groups.
 * Descriptors: every variable in every descriptor set (0..7) is reflected. One layout is made per
 *   set index up to the highest used one (unused indices are empty), one descriptor set per
 *   non-empty set, and all of them are written and bound. Arrays are written for every element.
 *   Setting FSRUN_SET restricts the run to that one set, as before.
 * Environment (b<N> is the binding number; the per-binding variables apply to binding N of any set,
 * and FSRUN_..._s<S>b<N> applies to binding N of set S only and wins when both are present):
 *   FSRUN_TEX_SIZE=WxH        size of sampled 2D images (default: the target size)
 *   FSRUN_TEX_SIZE_b<N>=WxH   override one sampled or storage 2D image's size
 *   FSRUN_TEX_SIZE_b<N>=WxHxD required with FSRUN_TEX_FILE for an uncompressed sampled 3D image
 *   FSRUN_OUTPUT=s<S>b<N>     select a compute storage image or file-backed SSBO for readback
 *   FSRUN_RESET_s<S>b<N>=1    restore this file-backed SSBO before each repeat (e.g. counters)
 *   FSRUN_TEX_FILE_b<N>=file  tightly packed mip 0 of one image, x fastest and z slices consecutive
 *   FSRUN_FIRST_LAYER_b<N>=1  repeat one raw layer across a sampled 2D array. Use only when
 *                             the shader reads layer zero or all layers are identical.
 *   FSRUN_GROUPS=XxY          explicit compute group counts, independent of output size
 *   FSRUN_INDIRECT=1          submit FSRUN_GROUPS through a host-filled indirect buffer
 *   FSRUN_ROBUST=1            require robustBufferAccess
 *   FSRUN_ROBUST_IMAGE=1      require robustImageAccess (Vulkan 1.3), plus runtimeDescriptorArray
 *                             and shaderDemoteToHelperInvocation if declared by the main module
 *   FSRUN_STREAM=1            reuse the pipeline, read one run command per line until EOF
 *   FSRUN_WINDOW=1            print submit loop bounds in CLOCK_MONOTONIC_RAW ns
 *   FSRUN_TEX_FORMAT_b<N>=F   VkFormat of that image: 97 RGBA16F (default), 100 R32F, 37 RGBA8,
 *                             109 RGBA32F, 103 RG32F, 123 RGB9E5 (raw only), 126 D32F,
 *                             131-146 BC1-BC7 (random blocks; the mode
 *                             setting does not apply, width and height must be multiples of 4)
 *   FSRUN_TEX_MODE_b<N>=M     0 smooth pattern plus noise in [0.05, 0.95] (default), 1 constant
 *                             0.5, 2 depth-like: ramp across x with steps
 *   FSRUN_UBO_b<N>=file       contents of that uniform buffer (default zero)
 *   FSRUN_SSBO_b<N>=file      storage buffer bytes, descriptor range defaults to file size
 *   FSRUN_SSBO_RANGE_s<S>b<N>=bytes  limit one file-backed SSBO descriptor to a nonempty
 *                             prefix. Readback and reset still use the entire file.
 *   FSRUN_TEX_STORAGE_b<N>=1  add STORAGE usage to this sampled image, e.g. for layout tests
 *   FSRUN_NEAREST_b<N>=1      nearest filtering for a non-comparison sampler (default linear)
 *   FSRUN_ANISO_b<N>=N        set maxAnisotropy on a linear non-comparison sampler (1 to device limit)
 *   FSRUN_SHADOW_b<N>=1       separate sampler with linear LESS_OR_EQUAL and opaque white border
 *   FSRUN_DYN_UBO=off         uniform buffers are UNIFORM_BUFFER_DYNAMIC: the contents start at
 *                             byte off of the buffer and off is the dynamic offset
 *   FSRUN_UBO_RANGE=bytes     descriptor range of every uniform buffer (default: whole buffer)
 *   FSRUN_UBO_RANGE_s<S>b<N>  override that range for a single uniform buffer binding
 *   FSRUN_SET=n               use only the variables of set n (default: all sets)
 *   FSRUN_PUSH=file           push-constant bytes (default zero)
 *   FSRUN_BDA=bytes           make a zero-filled buffer of that size with a device address (needs
 *                             Vulkan 1.2 and bufferDeviceAddress; requested only when this is set)
 *   FSRUN_BDA_FILE=file       copy this file into the start of that buffer (cut to its size)
 *   FSRUN_BDA_AT=o0,o1,...    write the buffer's 64-bit address at these byte offsets of the push
 *                             constants, after FSRUN_PUSH (decimal; an offset past the block is an
 *                             error). Without it nothing points at the buffer, and a shader that
 *                             loads through a zero pointer must not be run, only compiled.
 *   FSRUN_COMPILE_ONLY=1      stop after the pipeline has been created: call the trace snapshot
 *                             hook, print FSRUN_RESULT compile_only=1 bindings=<n> sets=<n>
 *                             push=<bytes> and exit 0 without submitting anything
 *   FSRUN_VS=file             vertex shader to use in place of the built-in full-screen
 *                             triangle, for a fragment shader that reads varyings (for example
 *                             fixtures/fsrun_vary16.vert: a vec4 at each of locations 0-15)
 *   FSRUN_VS_ENTRY=name       custom vertex entry point (default main)
 *   FSRUN_VS_SHARED=1         also expose the fragment shader's reflected layout to FSRUN_VS
 *   FSRUN_VERTICES=n          vertex count in the input, also the non-indexed draw count (default 3)
 *   FSRUN_VERTEX_FILE=file    packed 32-bit attributes for exactly FSRUN_VERTICES records
 *   FSRUN_VERTEX_STRIDE=n     bytes per vertex including optional trailing padding
 *   FSRUN_INDEX16=file        16-bit little-endian triangle-list indices into FSRUN_VERTEX_FILE
 *   FSRUN_INDEX32=file        as above, with 32-bit indices instead
 *   FSRUN_INSTANCES=n         instance count for a custom VS (default 1)
 *   FSRUN_VERTEX_COMPONENTS=3,2,u4  components per location from 0, 1..4 each, up to 16
 *                             locations. Default float32, prefix u for uint32.
 *                             Set both vertex options together with FSRUN_VS.
 *   FSRUN_PASSES=n            render passes or ordered compute dispatches per submission
 *   FSRUN_ORDERED=1           order successive colour writes between graphics passes
 *   FSRUN_SAMPLES=1|2|4|8     colour samples per pixel without sample shading or depth.
 *                             Resolve the selected target for readback outside the timed passes.
 *   FSRUN_RT=0..7             select a graphics colour attachment for hash and dump (default 0)
 *   FSRUN_RT=all              concatenate single-sample colour targets in attachment order
 *                             (each offset must be aligned to 4 bytes and its texel size)
 *   FSRUN_WRITE_MASK=15,7,0   decimal RGBA bitmask (0..15) per colour target, default 15
 *                             unwritten channels need defined initial contents for readback
 *   FSRUN_BLEND=over|straight|add  premultiplied over, straight alpha or additive on all targets
 *                             (default disabled). Clears to zero except RT0 with FSRUN_CCLEAR=2.
 *   FSRUN_DRAWS=n             full-screen draws per render pass (default 1): overdraw with the
 *                             same shader and state
 *   FSRUN_REBIND=1            bind alternating sets before every draw, including in FSRUN_RECORD.
 *                             One static UBO only. Set B flips bit 0 of byte 0 of A's data.
 *                             Start with A and continue alternating across passes.
 *   FSRUN_RECORD=1            time each graphics draw loop and stop before submitting the draws
 *   FSRUN_RECORD_KHZ=path     sample a CPU frequency file before and after each timed loop
 *   FSRUN_DEPTH=1             add a D32 depth attachment (cleared to 1.0), depth test
 *                             LESS_OR_EQUAL with depth write
 *   FSRUN_DEPTH_REVERSE=1     with FSRUN_DEPTH, clear to 0.0 and use GREATER_OR_EQUAL
 *   FSRUN_DSCLEAR_WIDTH=n     width in pixels of the left clear rectangle (default w / 2)
 *   FSRUN_DSCLEAR_DEPTH=f     depth of that rectangle in [0, 1] (default 0.25)
 *   FSRUN_DSCLEAR=1|2         with FSRUN_DEPTH: the colour targets are cleared to zero, the draws
 *                             are at depth 0.5, and vkCmdClearAttachments sets the depth of the left
 *                             half to 0.25 by default, before the draws (1) or
 *                             after them (2: the image must be the one without the clear). A
 *                             depth-only clear inside a pass with colour attachments; the result
 *                             line's zero= counts the all-zero bytes of target 0
 *   FSRUN_CCLEAR=1|2|3        vkCmdClearAttachments of colour target 0 over the whole render area
 *                             to (0.25, 0.5, 0.75, 1), with the draws scissored to the right half so
 *                             the left half shows the clear. 1: the pass clears to zero and the
 *                             clear comes before the draws; 2: the pass loads and the clear comes
 *                             before the draws; 3: the pass clears to zero and the clear comes after
 *                             the draws (the whole image is the clear colour)
 *   FSRUN_DUMP=file           write the selected target of the last frame (raw texels)
 * At start-up one line on stderr lists what was reflected (bindings, push size, colour outputs,
 * varying locations read).
 * Prints FSRUN_RESULT ... frame_us=<median wall time of submit + wait> hash=<FNV of selected target>.
 */
#define _POSIX_C_SOURCE 200809L
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>
#include <hardware/hwvulkan.h>
#include <dlfcn.h>
#include <errno.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "ird_spv.h"

#define CHECK(call) do { VkResult r = (call); if (r != VK_SUCCESS) { \
   fprintf(stderr, "%s failed: %d\n", #call, r); return 1; } } while (0)
#define LOAD(name) PFN_##name name = (PFN_##name)get(instance, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }
#define DLOAD(name) PFN_##name name = (PFN_##name)get_dev(device, #name); \
   if (!name) { fprintf(stderr, "%s missing\n", #name); return 1; }

#define MAX_BINDINGS 64
#define MAX_SETS 8
#define MAX_RT 8
#define MAX_VERTEX_ATTRS 16

enum { OpName = 5, OpEntryPoint = 15, OpCapability = 17, OpTypeInt = 21, OpTypeFloat = 22, OpTypeVector = 23,
       OpTypeMatrix = 24, OpTypeImage = 25, OpTypeSampler = 26, OpTypeSampledImage = 27,
       OpTypeArray = 28, OpTypeRuntimeArray = 29, OpTypeStruct = 30, OpTypePointer = 32,
       OpConstant = 43, OpVariable = 59, OpDecorate = 71, OpMemberDecorate = 72 };
enum { CapRuntimeDescriptorArray = 5302, CapDemoteToHelperInvocation = 5379 };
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
   case OpTypePointer: return 8; /* physical storage buffer address */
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

/* PREFIX_s<S>b<N> if set, else PREFIX_b<N>. */
static const char *
env_sb(const char *prefix, uint32_t set, uint32_t binding)
{
   char name[64];
   snprintf(name, sizeof(name), "%s_s%ub%u", prefix, set, binding);
   const char *v = getenv(name);
   if (v)
      return v;
   snprintf(name, sizeof(name), "%s_b%u", prefix, binding);
   return getenv(name);
}

static int
parse_extent(const char *s, uint32_t *x, uint32_t *y, uint32_t *z)
{
   uint32_t *dims[] = {x, y, z};
   const unsigned count = z ? 3 : 2;
   for (unsigned i = 0; i < count; i++) {
      char *end;
      errno = 0;
      unsigned long n = strtoul(s, &end, 10);
      if (*s < '0' || *s > '9' || !n || n > UINT32_MAX || errno ||
          *end != (i + 1 < count ? 'x' : '\0'))
         return 0;
      *dims[i] = n;
      s = end + 1;
   }
   return 1;
}

static const char *
descriptor_name(VkDescriptorType t)
{
   switch (t) {
   case VK_DESCRIPTOR_TYPE_SAMPLER: return "SAMPLER";
   case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER: return "COMBINED_IMAGE_SAMPLER";
   case VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE: return "SAMPLED_IMAGE";
   case VK_DESCRIPTOR_TYPE_STORAGE_IMAGE: return "STORAGE_IMAGE";
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER: return "UNIFORM_BUFFER";
   case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC: return "UNIFORM_BUFFER_DYNAMIC";
   case VK_DESCRIPTOR_TYPE_STORAGE_BUFFER: return "STORAGE_BUFFER";
   default: return "?";
   }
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
   case VK_FORMAT_R8_UNORM: return 1;
   case VK_FORMAT_R8G8B8A8_SNORM: case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
   case VK_FORMAT_E5B9G9R9_UFLOAT_PACK32: return 4;
   case VK_FORMAT_R16G16B16A16_SNORM: return 8;
   case VK_FORMAT_R32G32_UINT: return 8;
   case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: case VK_FORMAT_B8G8R8A8_UNORM:
   case VK_FORMAT_A2B10G10R10_UNORM_PACK32: case VK_FORMAT_R32_SFLOAT:
   case VK_FORMAT_R16G16_SFLOAT: case VK_FORMAT_R32_UINT: case VK_FORMAT_R32_SINT:
   case VK_FORMAT_D32_SFLOAT: return 4;
   case VK_FORMAT_R16_SFLOAT: return 2;
   case VK_FORMAT_R16G16B16A16_SFLOAT: case VK_FORMAT_R32G32_SFLOAT: return 8;
   case VK_FORMAT_R32G32B32A32_SFLOAT: return 16;
   default: return 0;
   }
}

/* Bytes per 4x4 block of the BC formats, 0 for the others. */
static uint32_t
bc_block_bytes(VkFormat f)
{
   if (f < VK_FORMAT_BC1_RGB_UNORM_BLOCK || f > VK_FORMAT_BC7_SRGB_BLOCK)
      return 0;
   return f <= VK_FORMAT_BC1_RGBA_SRGB_BLOCK || f == VK_FORMAT_BC4_UNORM_BLOCK || f == VK_FORMAT_BC4_SNORM_BLOCK
             ? 8 : 16;
}

/* Random blocks, without the reserved modes of BC6H and BC7. */
static void
fill_bc(uint8_t *out, VkFormat f, uint32_t w, uint32_t h, uint32_t binding)
{
   const uint32_t bytes = bc_block_bytes(f), blocks = (w / 4) * (h / 4);
   uint32_t n = 0x9e3779b1u * (binding + 1);

   for (uint32_t b = 0; b < blocks; b++, out += bytes) {
      for (uint32_t i = 0; i < bytes; i++) {
         n ^= n << 13; n ^= n >> 17; n ^= n << 5;
         out[i] = (uint8_t)(n >> 11);
      }
      if (f == VK_FORMAT_BC6H_UFLOAT_BLOCK || f == VK_FORMAT_BC6H_SFLOAT_BLOCK)
         out[0] &= ~2;
      else if (f >= VK_FORMAT_BC7_UNORM_BLOCK && !out[0])
         out[0] = 0x40;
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
         case VK_FORMAT_R32_SFLOAT: case VK_FORMAT_D32_SFLOAT: memcpy(out, v, 4); out += 4; break;
         case VK_FORMAT_R32G32_SFLOAT: memcpy(out, v, 8); out += 8; break;
         case VK_FORMAT_R32G32B32A32_SFLOAT: memcpy(out, v, 16); out += 16; break;
         case VK_FORMAT_R16G16B16A16_SFLOAT:
            for (uint32_t c = 0; c < 4; c++) { uint16_t hv = half(v[c]); memcpy(out, &hv, 2); out += 2; }
            break;
         default: memset(out, 0, bytes_per_texel(f)); out += bytes_per_texel(f);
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
   uint32_t set, binding, count;
   VkDescriptorType type;
   uint32_t size; /* buffers */
   uint32_t dim, arrayed, depth; /* images: SPIR-V Dim (1 2D, 2 3D, 3 Cube), Arrayed, Depth */
};

static unsigned
read_khz(FILE *file)
{
   char buf[32];
   ssize_t n = pread(fileno(file), buf, sizeof(buf) - 1, 0);
   if (n < 0) { perror("FSRUN_RECORD_KHZ"); exit(1); }
   buf[n] = 0;
   unsigned khz = strtoul(buf, NULL, 10);
   if (!khz) { fprintf(stderr, "Invalid CPU frequency\n"); exit(1); }
   return khz;
}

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
   const uint32_t dyn_off = getenv("FSRUN_DYN_UBO") ? strtoul(getenv("FSRUN_DYN_UBO"), NULL, 10) : 0;
   uint32_t dyn_offs[64];
   for (unsigned i = 0; i < 64; i++)
      dyn_offs[i] = dyn_off;
   uint32_t passes = 1;
   const char *pass_count = getenv("FSRUN_PASSES");
   if (pass_count) {
      char *end;
      unsigned long count = strtoul(pass_count, &end, 10);
      if (*pass_count < '0' || *pass_count > '9' || *end || !count || count > UINT32_MAX) {
         fprintf(stderr, "FSRUN_PASSES must be a positive 32-bit integer\n");
         return 2;
      }
      passes = count;
   }
   const int only_set = getenv("FSRUN_SET") != NULL;
   const char *rebind_opt = getenv("FSRUN_REBIND");
   const int rebind = rebind_opt && !strcmp(rebind_opt, "1");
   if (rebind_opt && !rebind && strcmp(rebind_opt, "0")) {
      fprintf(stderr, "FSRUN_REBIND must be 0 or 1\n");
      return 2;
   }
   uint32_t want_set = only_set ? strtoul(getenv("FSRUN_SET"), NULL, 10) : 0;
   if (want_set >= MAX_SETS) { fprintf(stderr, "FSRUN_SET: at most %u sets\n", MAX_SETS - 1); return 1; }
   const int compile_only = getenv("FSRUN_COMPILE_ONLY") && getenv("FSRUN_COMPILE_ONLY")[0] == '1';
   const int bda = getenv("FSRUN_BDA") != NULL;
   const uint64_t bda_bytes = bda ? strtoull(getenv("FSRUN_BDA"), NULL, 10) : 0;
   if (bda && !bda_bytes) { fprintf(stderr, "FSRUN_BDA: size must be above zero\n"); return 1; }
   uint32_t tex_w = w, tex_h = h;
   if (getenv("FSRUN_TEX_SIZE") && !parse_extent(getenv("FSRUN_TEX_SIZE"), &tex_w, &tex_h, NULL)) {
      fprintf(stderr, "FSRUN_TEX_SIZE requires positive WxH\n");
      return 2;
   }
   const int robust = getenv("FSRUN_ROBUST") && atoi(getenv("FSRUN_ROBUST"));
   const int robust_image = getenv("FSRUN_ROBUST_IMAGE") && atoi(getenv("FSRUN_ROBUST_IMAGE"));
   const int stream = getenv("FSRUN_STREAM") && atoi(getenv("FSRUN_STREAM"));
   if (stream && (compile_only || (getenv("FSRUN_RECORD") && atoi(getenv("FSRUN_RECORD"))))) {
      fprintf(stderr, "FSRUN_STREAM requires a submitting pipeline\n");
      return 2;
   }
   const int window = stream || (getenv("FSRUN_WINDOW") && atoi(getenv("FSRUN_WINDOW")));

   size_t spv_size;
   spv = read_file(argv[2], &spv_size);
   spv_words = spv_size / 4;
   if (spv_words < 5 || spv[0] != 0x07230203) { fprintf(stderr, "not SPIR-V\n"); return 1; }
   spv_bound = spv[3];
   def = calloc(spv_bound, sizeof(*def));
   const char *entry = NULL;
   int compute = 0;
   int runtime_array = 0, demote = 0;
   uint32_t local[3] = {1, 1, 1};
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16) {
      uint32_t op = spv[i] & 0xffff;
      uint32_t words = spv[i] >> 16;
      if (!words || words > spv_words - i || (op == OpCapability && words != 2)) {
         fprintf(stderr, "bad SPIR-V\n");
         return 1;
      }
      if (op == OpCapability) {
         runtime_array |= spv[i + 1] == CapRuntimeDescriptorArray;
         demote |= spv[i + 1] == CapDemoteToHelperInvocation;
      }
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
   const char *write_mask = getenv("FSRUN_WRITE_MASK");
   if (compute && write_mask) {
      fprintf(stderr, "FSRUN_WRITE_MASK requires a graphics pipeline\n");
      return 2;
   }
   const char *blend = getenv("FSRUN_BLEND");
   if (blend && (compute || (strcmp(blend, "over") && strcmp(blend, "straight") &&
                             strcmp(blend, "add")))) {
      fprintf(stderr, "FSRUN_BLEND requires graphics and one of over, straight, add\n");
      return 2;
   }
   uint32_t gx = 0, gy = 0;
   if (getenv("FSRUN_GROUPS") && (!compute || !parse_extent(getenv("FSRUN_GROUPS"), &gx, &gy, NULL))) {
      fprintf(stderr, "FSRUN_GROUPS requires a compute shader and positive XxY\n");
      return 2;
   }
   const int indirect = getenv("FSRUN_INDIRECT") && atoi(getenv("FSRUN_INDIRECT"));
   if (indirect && !gx) {
      fprintf(stderr, "FSRUN_INDIRECT requires FSRUN_GROUPS\n");
      return 2;
   }
   const int shared_vs = getenv("FSRUN_VS_SHARED") && atoi(getenv("FSRUN_VS_SHARED"));
   const char *vs_entry = getenv("FSRUN_VS_ENTRY");
   const char *vertex_file = getenv("FSRUN_VERTEX_FILE");
   const char *components = getenv("FSRUN_VERTEX_COMPONENTS");
   const char *stride = getenv("FSRUN_VERTEX_STRIDE");
   const char *idx16 = getenv("FSRUN_INDEX16"), *idx32 = getenv("FSRUN_INDEX32");
   const char *index_file = idx16 ? idx16 : idx32;
   if ((idx16 && idx32) || (index_file && !*index_file) ||
       ((index_file || stride) && !vertex_file)) {
      fprintf(stderr, "Use at most one nonempty FSRUN_INDEX16/32 file. Indices and stride require FSRUN_VERTEX_FILE\n");
      return 2;
   }
   if ((shared_vs || getenv("FSRUN_INSTANCES") || getenv("FSRUN_VERTICES") ||
        vs_entry || vertex_file || components) &&
       (compute || !getenv("FSRUN_VS") || !*getenv("FSRUN_VS"))) {
      fprintf(stderr, "Custom vertex options require a graphics pipeline with FSRUN_VS\n");
      return 2;
   }
   if (vs_entry && !*vs_entry) {
      fprintf(stderr, "FSRUN_VS_ENTRY cannot be empty\n");
      return 2;
   }
   uint32_t vertices = 3, instances = 1;
   const char *counts[] = {"FSRUN_VERTICES", "FSRUN_INSTANCES"};
   uint32_t *values[] = {&vertices, &instances};
   for (unsigned i = 0; i < 2; i++) {
      const char *s = getenv(counts[i]);
      if (!s)
         continue;
      char *end;
      unsigned long long n = strtoull(s, &end, 10);
      if (*s < '0' || *s > '9' || *end || !n || n > UINT32_MAX) {
         fprintf(stderr, "%s requires a positive 32-bit integer\n", counts[i]);
         return 2;
      }
      *values[i] = n;
   }
   VkVertexInputBindingDescription vertex_binding = {.inputRate = VK_VERTEX_INPUT_RATE_VERTEX};
   VkVertexInputAttributeDescription attrs[MAX_VERTEX_ATTRS];
   uint32_t attr_count = 0;
   if (vertex_file || components) {
      if (!vertex_file || !*vertex_file || !components || !*components) {
         fprintf(stderr, "FSRUN_VERTEX_FILE and FSRUN_VERTEX_COMPONENTS must be set together\n");
         return 2;
      }
      static const VkFormat formats[] = {VK_FORMAT_R32_SFLOAT, VK_FORMAT_R32G32_SFLOAT,
         VK_FORMAT_R32G32B32_SFLOAT, VK_FORMAT_R32G32B32A32_SFLOAT};
      static const VkFormat uint_formats[] = {VK_FORMAT_R32_UINT, VK_FORMAT_R32G32_UINT,
         VK_FORMAT_R32G32B32_UINT, VK_FORMAT_R32G32B32A32_UINT};
      for (const char *s = components; ; s += 2) {
         const int integer = *s == 'u';
         if (integer)
            s++;
         if (attr_count == MAX_VERTEX_ATTRS || *s < '1' || *s > '4' || (s[1] && s[1] != ',')) {
            fprintf(stderr, "FSRUN_VERTEX_COMPONENTS requires 1..%u comma-separated values in 1..4 or u1..u4\n",
                    MAX_VERTEX_ATTRS);
            return 2;
         }
         unsigned n = *s - '0';
         attrs[attr_count] = (VkVertexInputAttributeDescription){
            .location = attr_count, .format = integer ? uint_formats[n - 1] : formats[n - 1],
            .offset = vertex_binding.stride};
         attr_count++;
         vertex_binding.stride += n * sizeof(float);
         if (!s[1])
            break;
      }
   }
   if (stride) {
      char *end;
      unsigned long long n = strtoull(stride, &end, 10);
      if (*stride < '0' || *stride > '9' || *end || n < vertex_binding.stride ||
          n > UINT32_MAX || n % 4) {
         fprintf(stderr, "FSRUN_VERTEX_STRIDE must be a multiple of 4 covering all attributes\n");
         return 2;
      }
      vertex_binding.stride = n;
   }
   const VkShaderStageFlags stage = compute ? VK_SHADER_STAGE_COMPUTE_BIT :
      VK_SHADER_STAGE_FRAGMENT_BIT | (shared_vs ? VK_SHADER_STAGE_VERTEX_BIT : 0);
   const VkPipelineStageFlags shader_stage =
      compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT :
      VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | (shared_vs ? VK_PIPELINE_STAGE_VERTEX_SHADER_BIT : 0);
   const VkPipelineBindPoint bind_point =
      compute ? VK_PIPELINE_BIND_POINT_COMPUTE : VK_PIPELINE_BIND_POINT_GRAPHICS;

   struct binding bindings[MAX_BINDINGS] = {0};
   uint32_t n_bindings = 0, push_size = 0, n_rt = 0, max_set = only_set ? want_set : 0;
   uint32_t inputs[64], n_inputs = 0;
   for (uint32_t i = 5; i < spv_words; i += spv[i] >> 16) {
      if ((spv[i] & 0xffff) != OpVariable)
         continue;
      uint32_t id = spv[i + 2], sc = spv[i + 3];
      uint32_t type = spv[def[spv[i + 1]] + 3];
      if (sc == ScOutput) {
         uint32_t loc = decoration(id, DecLocation, ~0u);
         if (loc != ~0u && loc + 1 > n_rt) n_rt = loc + 1;
      } else if (sc == ScInput) {
         if (decoration(id, DecBuiltIn, ~0u) == ~0u) {
            uint32_t loc = decoration(id, DecLocation, 0);
            if (!getenv("FSRUN_VS"))
               fprintf(stderr, "warning: varying input at location %u is not driven\n", loc);
            if (n_inputs < 64) inputs[n_inputs++] = loc;
         }
      } else if (sc == ScPushConstant) {
         push_size = (type_size(type) + 3) & ~3u;
      } else if (sc == ScUniformConstant || sc == ScUniform || sc == ScStorageBuffer) {
         uint32_t set_index = decoration(id, DecDescriptorSet, 0);
         if (only_set && set_index != want_set) {
            fprintf(stderr, "variable in set %u ignored\n", set_index);
            continue;
         }
         if (set_index >= MAX_SETS) { fprintf(stderr, "descriptor set %u: at most %u sets\n", set_index, MAX_SETS - 1); return 1; }
         if (n_bindings >= MAX_BINDINGS) { fprintf(stderr, "too many bindings\n"); return 1; }
         if (set_index > max_set) max_set = set_index;
         struct binding *b = &bindings[n_bindings++];
         b->set = set_index;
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
         case OpTypeSampledImage: {
            const uint32_t *it = (t[0] & 0xffff) == OpTypeSampledImage ? &spv[def[t[2]]] : t;
            if (it[3] < 1 || it[3] > 3 || it[6]) {
               fprintf(stderr, "binding %u: only 2D, 3D and cube images, single sampled\n", b->binding);
               return 1;
            }
            if (it[3] == 2 && (it[4] == 1 || it[5] || it[7] != 1 || b->count != 1)) {
               fprintf(stderr, "binding %u: only a single sampled 3D colour image is supported\n", b->binding);
               return 1;
            }
            b->dim = it[3]; b->depth = it[4] == 1; b->arrayed = it[5];
            b->type = (t[0] & 0xffff) == OpTypeSampledImage ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                      : it[7] == 2 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
            break;
         }
         case OpTypeSampler: b->type = VK_DESCRIPTOR_TYPE_SAMPLER; break;
         case OpTypeStruct:
            b->type = sc == ScStorageBuffer || decoration(type, DecBufferBlock, 0)
                         ? VK_DESCRIPTOR_TYPE_STORAGE_BUFFER : VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
            b->size = type_size(type);
            if (b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && getenv("FSRUN_DYN_UBO"))
               b->type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            break;
         default: fprintf(stderr, "binding %u: unsupported type\n", b->binding); return 1;
         }
      }
   }
   if (rebind && (compute || compile_only || only_set || n_bindings != 1 ||
                  bindings[0].type != VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                  bindings[0].count != 1 || getenv("FSRUN_UBO_RANGE") ||
                  env_sb("FSRUN_UBO_RANGE", bindings[0].set, bindings[0].binding))) {
      fprintf(stderr, "FSRUN_REBIND requires graphics draws with one non-dynamic UBO, "
                      "without FSRUN_SET or FSRUN_UBO_RANGE\n");
      return 2;
   }
   fprintf(stderr, "FSRUN_REFLECT bindings=%u:", n_bindings);
   for (uint32_t i = 0; i < n_bindings; i++)
      fprintf(stderr, " [set %u binding %u %s x%u]", bindings[i].set, bindings[i].binding,
              descriptor_name(bindings[i].type), bindings[i].count);
   fprintf(stderr, " push=%u colour_outputs=%u varyings=", push_size, n_rt);
   for (uint32_t i = 0; i < n_inputs; i++)
      fprintf(stderr, "%s%u", i ? "," : "", inputs[i]);
   fprintf(stderr, "%s\n", n_inputs ? "" : "none");
   if (n_rt < 1) n_rt = 1;
   if (compute) n_rt = 0; /* the first storage image is the target */
   if (n_rt > MAX_RT) { fprintf(stderr, "too many colour outputs\n"); return 1; }
   VkPipelineColorBlendAttachmentState cba[MAX_RT] = {0};
   for (uint32_t i = 0; i < n_rt; i++) {
      cba[i].colorWriteMask = 0xf;
      if (blend) {
         cba[i].blendEnable = VK_TRUE;
         cba[i].colorBlendOp = cba[i].alphaBlendOp = VK_BLEND_OP_ADD;
         cba[i].srcColorBlendFactor =
            !strcmp(blend, "straight") ? VK_BLEND_FACTOR_SRC_ALPHA : VK_BLEND_FACTOR_ONE;
         cba[i].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
         cba[i].dstColorBlendFactor = cba[i].dstAlphaBlendFactor =
            !strcmp(blend, "add") ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
      }
      if (!write_mask)
         continue;
      char *end;
      errno = 0;
      unsigned long mask = strtoul(write_mask, &end, 10);
      if (*write_mask < '0' || *write_mask > '9' || errno || mask > 15 ||
          *end != (i + 1 < n_rt ? ',' : '\0')) {
         fprintf(stderr, "FSRUN_WRITE_MASK requires exactly %u comma-separated decimal masks in 0..15\n", n_rt);
         return 2;
      }
      cba[i].colorWriteMask = mask;
      write_mask = end + 1;
   }
   const char *rt_index = getenv("FSRUN_RT");
   const int all_rt = !compute && rt_index && !strcmp(rt_index, "all");
   uint32_t selected_rt = 0;
   if (rt_index && !all_rt) {
      if (compute || *rt_index < '0' || *rt_index > '7' || rt_index[1] ||
          (uint32_t)(*rt_index - '0') >= n_rt) {
         fprintf(stderr, "FSRUN_RT requires all or a graphics attachment index in 0..7 below rt=%u\n", n_rt);
         return 1;
      }
      selected_rt = *rt_index - '0';
   }
   VkFormat rt_format[MAX_RT];
   for (uint32_t i = 0; i < n_rt; i++)
      rt_format[i] = argc > 6 + (int)i ? strtoul(argv[6 + i], NULL, 10) : VK_FORMAT_R16G16B16A16_SFLOAT;
   if (rt_index && !bytes_per_texel(rt_format[selected_rt])) {
      fprintf(stderr, "FSRUN_RT: unsupported readback format %u\n", rt_format[selected_rt]);
      return 1;
   }
   VkDeviceSize offsets[MAX_RT] = {0}, total_bytes = 0;
   if (all_rt) {
      for (uint32_t i = 0; i < n_rt; i++) {
         uint32_t bytes = bytes_per_texel(rt_format[i]);
         if (!bytes || total_bytes % 4 || total_bytes % bytes ||
             (VkDeviceSize)w * h > (SIZE_MAX - total_bytes) / bytes) {
            fprintf(stderr, "FSRUN_RT=all: unsupported format, size or offset at target %u\n", i);
            return 1;
         }
         offsets[i] = total_bytes;
         total_bytes += (VkDeviceSize)w * h * bytes;
      }
   }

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
      .pApplicationName = "g2_fsrun",
      .apiVersion = robust_image ? VK_API_VERSION_1_3 : bda ? VK_API_VERSION_1_2 : VK_API_VERSION_1_1};
   VkInstanceCreateInfo instance_info = {.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO,
      .pApplicationInfo = &application};
   VkInstance instance;
   CHECK(create(&instance_info, NULL, &instance));
   LOAD(vkEnumeratePhysicalDevices);
   LOAD(vkGetPhysicalDeviceProperties);
   LOAD(vkGetPhysicalDeviceImageFormatProperties);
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
   if (gx > props.limits.maxComputeWorkGroupCount[0] || gy > props.limits.maxComputeWorkGroupCount[1]) {
      fprintf(stderr, "FSRUN_GROUPS exceeds device limits\n");
      return 2;
   }
   VkPhysicalDeviceMemoryProperties mp;
   vkGetPhysicalDeviceMemoryProperties(physical, &mp);
   VkPhysicalDeviceFeatures features;
   vkGetPhysicalDeviceFeatures(physical, &features);
   for (uint32_t i = 1; i < n_rt; i++) {
      if (!features.independentBlend && cba[i].colorWriteMask != cba[0].colorWriteMask) {
         fprintf(stderr, "Different FSRUN_WRITE_MASK values require independentBlend\n");
         return 2;
      }
   }
   if (robust && !features.robustBufferAccess) {
      fprintf(stderr, "FSRUN_ROBUST requires robustBufferAccess\n");
      return 1;
   }
   if (robust_image && props.apiVersion < VK_API_VERSION_1_3) {
      fprintf(stderr, "FSRUN_ROBUST_IMAGE requires Vulkan 1.3\n");
      return 1;
   }
   features.robustBufferAccess = robust != 0;
   float priority = 1.0f;
   VkDeviceQueueCreateInfo queue_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO,
      .queueFamilyIndex = 0, .queueCount = 1, .pQueuePriorities = &priority};
   VkPhysicalDeviceBufferDeviceAddressFeatures bda_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES,
      .bufferDeviceAddress = VK_TRUE};
   VkPhysicalDeviceImageRobustnessFeatures image_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES,
      .pNext = bda ? &bda_features : NULL, .robustImageAccess = VK_TRUE};
   /* Only the Vulkan 1.3 path chains image_features into device creation. */
   VkPhysicalDeviceDescriptorIndexingFeatures indexing_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES,
      .pNext = image_features.pNext, .runtimeDescriptorArray = VK_TRUE};
   if (runtime_array)
      image_features.pNext = &indexing_features;
   VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures demote_features = {
      .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES,
      .pNext = image_features.pNext, .shaderDemoteToHelperInvocation = VK_TRUE};
   if (demote)
      image_features.pNext = &demote_features;
   VkDeviceCreateInfo device_info = {.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO,
      .pNext = robust_image ? (void *)&image_features : bda ? &bda_features : NULL,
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
   DLOAD(vkCmdBindIndexBuffer); DLOAD(vkCmdDrawIndexed);
   DLOAD(vkCmdEndRenderPass); DLOAD(vkCmdDraw); DLOAD(vkCmdClearAttachments); DLOAD(vkCmdSetViewport); DLOAD(vkCmdSetScissor);
   DLOAD(vkCmdPipelineBarrier); DLOAD(vkCmdCopyImageToBuffer); DLOAD(vkCmdCopyBufferToImage);
   DLOAD(vkCmdResolveImage);
   DLOAD(vkCreateFence); DLOAD(vkResetFences); DLOAD(vkQueueSubmit); DLOAD(vkWaitForFences);
   DLOAD(vkCreateComputePipelines); DLOAD(vkCmdDispatch); DLOAD(vkCmdDispatchIndirect);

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
#define IMAGE(img, view, fmt, iw, ih, use, ns) \
   IMAGE_EX(img, view, fmt, iw, ih, 1, use, 1, 0, VK_IMAGE_VIEW_TYPE_2D, VK_IMAGE_ASPECT_COLOR_BIT, ns)
#define IMAGE_EX(img, view, fmt, iw, ih, depth, use, layers, cflags, vtype, aspect, ns) do { \
      VkImageCreateInfo ii_ = {.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .flags = (cflags), \
         .imageType = (vtype) == VK_IMAGE_VIEW_TYPE_3D ? VK_IMAGE_TYPE_3D : VK_IMAGE_TYPE_2D, \
         .format = (fmt), .extent = {(iw), (ih), (depth)}, .mipLevels = 1, \
         .arrayLayers = (layers), .samples = (ns), .tiling = VK_IMAGE_TILING_OPTIMAL, \
         .usage = (use)}; \
      CHECK(vkCreateImage(device, &ii_, NULL, &img)); \
      VkMemoryRequirements req_; vkGetImageMemoryRequirements(device, img, &req_); \
      VkMemoryAllocateInfo ai_ = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, \
         .allocationSize = req_.size, .memoryTypeIndex = memory_type(&mp, req_.memoryTypeBits, \
            VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)}; \
      VkDeviceMemory mem_; CHECK(vkAllocateMemory(device, &ai_, NULL, &mem_)); \
      CHECK(vkBindImageMemory(device, img, mem_, 0)); \
      VkImageViewCreateInfo vi_ = {.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = img, \
         .viewType = (vtype), .format = (fmt), \
         .subresourceRange = {(aspect), 0, 1, 0, (layers)}}; \
      CHECK(vkCreateImageView(device, &vi_, NULL, &view)); } while (0)

   /* Buffer behind FSRUN_BDA, and the push-constant bytes (with its address patched in). */
   uint64_t bda_address = 0;
   if (bda) {
      DLOAD(vkGetBufferDeviceAddress);
      VkBufferCreateInfo bci = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bda_bytes,
         .usage = VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT};
      VkBuffer bda_buffer;
      CHECK(vkCreateBuffer(device, &bci, NULL, &bda_buffer));
      VkMemoryRequirements bda_req;
      vkGetBufferMemoryRequirements(device, bda_buffer, &bda_req);
      VkMemoryAllocateFlagsInfo afi = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO,
         .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
      VkMemoryAllocateInfo bai_mem = {.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &afi,
         .allocationSize = bda_req.size, .memoryTypeIndex = memory_type(&mp, bda_req.memoryTypeBits,
            VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)};
      VkDeviceMemory bda_memory;
      CHECK(vkAllocateMemory(device, &bai_mem, NULL, &bda_memory));
      CHECK(vkBindBufferMemory(device, bda_buffer, bda_memory, 0));
      uint8_t *bda_mapped;
      CHECK(vkMapMemory(device, bda_memory, 0, VK_WHOLE_SIZE, 0, (void **)&bda_mapped));
      memset(bda_mapped, 0, bda_bytes);
      if (getenv("FSRUN_BDA_FILE")) {
         size_t file_size;
         uint8_t *data = read_file(getenv("FSRUN_BDA_FILE"), &file_size);
         memcpy(bda_mapped, data, file_size < bda_bytes ? file_size : bda_bytes);
      }
      VkBufferDeviceAddressInfo bai = {.sType = VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO,
         .buffer = bda_buffer};
      bda_address = vkGetBufferDeviceAddress(device, &bai);
      fprintf(stderr, "FSRUN_BDA: %llu bytes at 0x%llx\n", (unsigned long long)bda_bytes,
              (unsigned long long)bda_address);
   }
   uint8_t push[256] = {0};
   if (push_size > sizeof(push)) { fprintf(stderr, "push constants above %zu bytes\n", sizeof(push)); return 1; }
   if (getenv("FSRUN_PUSH")) {
      size_t size;
      uint8_t *data = read_file(getenv("FSRUN_PUSH"), &size);
      memcpy(push, data, size < sizeof(push) ? size : sizeof(push));
   }
   if (getenv("FSRUN_BDA_AT")) {
      if (!bda) { fprintf(stderr, "FSRUN_BDA_AT needs FSRUN_BDA\n"); return 1; }
      for (const char *p = getenv("FSRUN_BDA_AT");;) {
         char *end;
         errno = 0;
         unsigned long long off = strtoull(p, &end, 10);
         if (*p < '0' || *p > '9' || errno == ERANGE || (*end && *end != ',')) {
            fprintf(stderr, "FSRUN_BDA_AT: bad list\n");
            return 1;
         }
         if (push_size < 8 || off > push_size - 8) {
            fprintf(stderr, "FSRUN_BDA_AT: offset %llu is past the %u-byte push block\n", off, push_size);
            return 1;
         }
         for (uint32_t k = 0; k < 8; k++) /* little endian */
            push[off + k] = (uint8_t)(bda_address >> (8 * k));
         if (!*end)
            break;
         p = end + 1;
      }
   }

   /* Colour targets. */
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   const char *sample_count = getenv("FSRUN_SAMPLES");
   if (sample_count) {
      if (!*sample_count || sample_count[1] || !strchr("1248", *sample_count) ||
          compute || !n_rt || (*sample_count != '1' && getenv("FSRUN_DEPTH"))) {
         fprintf(stderr, "FSRUN_SAMPLES needs 1, 2, 4 or 8, colour targets and no multisampled depth\n");
         return 2;
      }
      samples = (VkSampleCountFlagBits)(*sample_count - '0');
   }
   if (all_rt && samples != VK_SAMPLE_COUNT_1_BIT) {
      fprintf(stderr, "FSRUN_RT=all requires single-sample colour targets\n");
      return 2;
   }
   VkImage rt[MAX_RT];
   VkImageView rt_view[MAX_RT];
   VkAttachmentDescription att[MAX_RT];
   VkAttachmentReference ref[MAX_RT];
   for (uint32_t i = 0; i < n_rt; i++) {
      VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
      if (blend) {
         LOAD(vkGetPhysicalDeviceFormatProperties);
         VkFormatProperties format_props;
         vkGetPhysicalDeviceFormatProperties(physical, rt_format[i], &format_props);
         if (!(format_props.optimalTilingFeatures & VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT)) {
            fprintf(stderr, "FSRUN_BLEND unsupported for target %u format %u\n", i, rt_format[i]);
            return 2;
         }
      }
      if (samples == VK_SAMPLE_COUNT_1_BIT) {
         usage |= VK_IMAGE_USAGE_SAMPLED_BIT;
      } else {
         VkImageFormatProperties limits;
         if (vkGetPhysicalDeviceImageFormatProperties(physical, rt_format[i], VK_IMAGE_TYPE_2D,
               VK_IMAGE_TILING_OPTIMAL, usage, 0, &limits) != VK_SUCCESS || !(limits.sampleCounts & samples)) {
            fprintf(stderr, "Unsupported sample count %u for format %u\n", samples, rt_format[i]);
            return 2;
         }
      }
      IMAGE(rt[i], rt_view[i], rt_format[i], w, h, usage, samples);
      att[i] = (VkAttachmentDescription){.format = rt_format[i], .samples = samples,
         .loadOp = (!blend || i == 0) && getenv("FSRUN_CCLEAR") && atoi(getenv("FSRUN_CCLEAR")) == 2
                   ? VK_ATTACHMENT_LOAD_OP_LOAD
                   : blend || getenv("FSRUN_DSCLEAR") || getenv("FSRUN_CCLEAR")
                   ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_GENERAL, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
      ref[i] = (VkAttachmentReference){i, VK_IMAGE_LAYOUT_GENERAL};
   }
   const int with_depth = getenv("FSRUN_DEPTH") != NULL && !compute;
   const uint32_t draws = getenv("FSRUN_DRAWS") ? strtoul(getenv("FSRUN_DRAWS"), NULL, 10) : 1;
   const int record = getenv("FSRUN_RECORD") && atoi(getenv("FSRUN_RECORD"));
   if (record && compute) {
      fprintf(stderr, "FSRUN_RECORD requires a graphics pipeline\n");
      return 1;
   }
   FILE *khz = NULL;
   if (record && getenv("FSRUN_RECORD_KHZ")) {
      khz = fopen(getenv("FSRUN_RECORD_KHZ"), "r");
      if (!khz) { perror("FSRUN_RECORD_KHZ"); return 1; }
   }
   const uint32_t dsclear = with_depth && getenv("FSRUN_DSCLEAR") ? strtoul(getenv("FSRUN_DSCLEAR"), NULL, 10) : 0;
   const char *reverse = getenv("FSRUN_DEPTH_REVERSE");
   const char *clear_width = getenv("FSRUN_DSCLEAR_WIDTH");
   const char *clear_depth = getenv("FSRUN_DSCLEAR_DEPTH");
   if (reverse && (!with_depth || (strcmp(reverse, "0") && strcmp(reverse, "1")))) {
      fprintf(stderr, "FSRUN_DEPTH_REVERSE requires FSRUN_DEPTH and a value of 0 or 1\n");
      return 2;
   }
   const int reverse_z = reverse && !strcmp(reverse, "1");
   uint32_t ds_width = w / 2;
   float ds_depth = 0.25f;
   if ((clear_width || clear_depth) && dsclear != 1 && dsclear != 2) {
      fprintf(stderr, "Depth rectangle overrides require FSRUN_DEPTH and FSRUN_DSCLEAR=1 or 2\n");
      return 2;
   }
   if (clear_width) {
      char *end;
      unsigned long n = strtoul(clear_width, &end, 10);
      if (*clear_width < '1' || *clear_width > '9' || *end || !n || n > w) {
         fprintf(stderr, "FSRUN_DSCLEAR_WIDTH must be in [1, %u]\n", w);
         return 2;
      }
      ds_width = n;
   }
   if (clear_depth) {
      char *end;
      ds_depth = strtof(clear_depth, &end);
      if (end == clear_depth || *end || !isfinite(ds_depth) || ds_depth < 0 || ds_depth > 1) {
         fprintf(stderr, "FSRUN_DSCLEAR_DEPTH must be in [0, 1]\n");
         return 2;
      }
   }
   VkAttachmentDescription att_all[MAX_RT + 1];
   VkImageView view_all[MAX_RT + 1];
   VkAttachmentReference depth_ref = {n_rt, VK_IMAGE_LAYOUT_GENERAL};
   memcpy(att_all, att, sizeof(att[0]) * n_rt);
   memcpy(view_all, rt_view, sizeof(rt_view[0]) * n_rt);
   if (with_depth) {
      VkImage depth_image;
      IMAGE_EX(depth_image, view_all[n_rt], VK_FORMAT_D32_SFLOAT, w, h, 1,
               VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, 1, 0, VK_IMAGE_VIEW_TYPE_2D,
               VK_IMAGE_ASPECT_DEPTH_BIT, VK_SAMPLE_COUNT_1_BIT);
      att_all[n_rt] = (VkAttachmentDescription){.format = VK_FORMAT_D32_SFLOAT,
         .samples = VK_SAMPLE_COUNT_1_BIT,
         .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
         .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
         .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED, .finalLayout = VK_IMAGE_LAYOUT_GENERAL};
   }
   VkSubpassDescription sub = {.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS,
      .colorAttachmentCount = n_rt, .pColorAttachments = ref,
      .pDepthStencilAttachment = with_depth ? &depth_ref : NULL};
   VkRenderPassCreateInfo rpi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO,
      .attachmentCount = n_rt + with_depth, .pAttachments = att_all, .subpassCount = 1, .pSubpasses = &sub};
   VkRenderPass rp = VK_NULL_HANDLE;
   if (!compute)
      CHECK(vkCreateRenderPass(device, &rpi, NULL, &rp));
   VkFramebufferCreateInfo fi = {.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO,
      .renderPass = rp, .attachmentCount = n_rt + with_depth, .pAttachments = view_all,
      .width = w, .height = h, .layers = 1};
   VkFramebuffer fb = VK_NULL_HANDLE;
   if (!compute)
      CHECK(vkCreateFramebuffer(device, &fi, NULL, &fb));
   VkImage out_image = compute ? VK_NULL_HANDLE : rt[selected_rt];
   VkFormat out_format = compute ? VK_FORMAT_UNDEFINED : rt_format[selected_rt];
   const char *output = getenv("FSRUN_OUTPUT");
   uint8_t *out_ssbo = NULL;
   size_t out_ssbo_bytes = 0;
   struct reset_buffer { uint8_t *dst, *src; size_t bytes; };
   struct reset_buffer resets[MAX_BINDINGS];
   unsigned reset_count = 0;
   uint32_t out_w = w, out_h = h;

   /* Descriptors. */
   VkSamplerCreateInfo sci = {.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
      .magFilter = VK_FILTER_LINEAR, .minFilter = VK_FILTER_LINEAR,
      .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
      .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
   VkSampler sampler, sampler_cmp, nearest = VK_NULL_HANDLE, shadow = VK_NULL_HANDLE;
   CHECK(vkCreateSampler(device, &sci, NULL, &sampler));
   sci.compareEnable = VK_TRUE;
   sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
   CHECK(vkCreateSampler(device, &sci, NULL, &sampler_cmp));
   VkDescriptorSetLayoutBinding lb[MAX_BINDINGS];
   VkDescriptorPoolSize ps[MAX_BINDINGS];
   for (uint32_t i = 0; i < n_bindings; i++)
      ps[i] = (VkDescriptorPoolSize){bindings[i].type, bindings[i].count};
   /* One layout per set index up to the highest used; unused indices get an empty one. */
   VkDescriptorSetLayout dsl[MAX_SETS];
   uint32_t set_bindings[MAX_SETS] = {0}, n_sets = 0, set_dyn[MAX_SETS] = {0};
   for (uint32_t i = 0; i < n_bindings; i++)
      if (bindings[i].type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC)
         set_dyn[bindings[i].set] += bindings[i].count;
   for (uint32_t s = 0; s <= max_set; s++) {
      uint32_t nb = 0;
      for (uint32_t i = 0; i < n_bindings; i++)
         if (bindings[i].set == s)
            lb[nb++] = (VkDescriptorSetLayoutBinding){.binding = bindings[i].binding,
               .descriptorType = bindings[i].type, .descriptorCount = bindings[i].count,
               .stageFlags = stage};
      set_bindings[s] = nb;
      if (nb) n_sets++;
      VkDescriptorSetLayoutCreateInfo dsli = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
         .bindingCount = nb, .pBindings = lb};
      CHECK(vkCreateDescriptorSetLayout(device, &dsli, NULL, &dsl[s]));
   }
   VkPushConstantRange pcr = {stage, 0, push_size};
   VkPipelineLayoutCreateInfo pli = {.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
      .setLayoutCount = max_set + 1, .pSetLayouts = dsl,
      .pushConstantRangeCount = push_size ? 1 : 0, .pPushConstantRanges = &pcr};
   VkPipelineLayout layout;
   CHECK(vkCreatePipelineLayout(device, &pli, NULL, &layout));
   VkDescriptorSet sets[MAX_SETS] = {VK_NULL_HANDLE};
   VkDescriptorSet alternate = VK_NULL_HANDLE;
   if (n_bindings) {
      if (rebind)
         ps[0].descriptorCount++;
      VkDescriptorPoolCreateInfo dpi = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
         .maxSets = n_sets + rebind, .poolSizeCount = n_bindings, .pPoolSizes = ps};
      VkDescriptorPool pool;
      CHECK(vkCreateDescriptorPool(device, &dpi, NULL, &pool));
      for (uint32_t s = 0; s <= max_set; s++) {
         if (!set_bindings[s])
            continue;
         VkDescriptorSetAllocateInfo dsai = {.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = pool, .descriptorSetCount = 1, .pSetLayouts = &dsl[s]};
         CHECK(vkAllocateDescriptorSets(device, &dsai, &sets[s]));
         if (rebind)
            CHECK(vkAllocateDescriptorSets(device, &dsai, &alternate));
      }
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
      const char *ssbo_range = env_sb("FSRUN_SSBO_RANGE", b->set, b->binding);
      if (ssbo_range && (b->type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER || b->count != 1 ||
                         !env_sb("FSRUN_SSBO", b->set, b->binding))) {
         fprintf(stderr, "FSRUN_SSBO_RANGE requires one file-backed SSBO at set %u binding %u\n",
                 b->set, b->binding);
         return 2;
      }
      VkDescriptorBufferInfo alternate_info = {0};
      VkDescriptorImageInfo *dii = calloc(b->count, sizeof(*dii));
      VkDescriptorBufferInfo *dbi = calloc(b->count, sizeof(*dbi));
      VkSampler anisotropic = VK_NULL_HANDLE;
      const char *aniso = env_sb("FSRUN_ANISO", b->set, b->binding);
      if (aniso && (b->type == VK_DESCRIPTOR_TYPE_SAMPLER || b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
         const char *filter = env_sb("FSRUN_NEAREST", b->set, b->binding);
         const char *compare = env_sb("FSRUN_SHADOW", b->set, b->binding);
         if (b->depth || (filter && atoi(filter)) || (compare && !strcmp(compare, "1"))) {
            fprintf(stderr, "set %u binding %u: FSRUN_ANISO needs a linear non-comparison sampler\n",
                    b->set, b->binding);
            return 2;
         }
         char *end;
         errno = 0;
         float ratio = strtof(aniso, &end);
         if (!features.samplerAnisotropy || *aniso < '0' || *aniso > '9' || *end || errno ||
             !isfinite(ratio) || ratio < 1.0f || ratio > props.limits.maxSamplerAnisotropy) {
            fprintf(stderr, "set %u binding %u: FSRUN_ANISO requires samplerAnisotropy and a value from 1 to %g\n",
                    b->set, b->binding, props.limits.maxSamplerAnisotropy);
            return 2;
         }
         VkSamplerCreateInfo ai = sci;
         ai.compareEnable = VK_FALSE;
         ai.anisotropyEnable = VK_TRUE;
         ai.maxAnisotropy = ratio;
         CHECK(vkCreateSampler(device, &ai, NULL, &anisotropic));
      }
      for (uint32_t e = 0; e < b->count; e++) {
         /* Past 16 elements of one array the first ones are reused. */
         if (e >= 16) { dii[e] = dii[e - 16]; dbi[e] = dbi[e - 16]; continue; }
         dii[e] = (VkDescriptorImageInfo){.sampler = b->depth ? sampler_cmp : sampler};
         if (anisotropic) {
            dii[e].sampler = anisotropic;
         } else if (!b->depth && (b->type == VK_DESCRIPTOR_TYPE_SAMPLER ||
                                  b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER)) {
            const char *filter = env_sb("FSRUN_NEAREST", b->set, b->binding);
            const char *compare = env_sb("FSRUN_SHADOW", b->set, b->binding);
            if (compare && !strcmp(compare, "1")) {
               if (b->type != VK_DESCRIPTOR_TYPE_SAMPLER || (filter && atoi(filter))) {
                  fprintf(stderr, "set %u binding %u: FSRUN_SHADOW needs a separate linear sampler\n",
                          b->set, b->binding);
                  return 2;
               }
               if (!shadow) {
                  VkSamplerCreateInfo si = sci;
                  si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
                  si.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
                  CHECK(vkCreateSampler(device, &si, NULL, &shadow));
               }
               dii[e].sampler = shadow;
            } else if (filter && atoi(filter)) {
               if (!nearest) {
                  VkSamplerCreateInfo ni = sci;
                  ni.compareEnable = VK_FALSE;
                  ni.minFilter = ni.magFilter = VK_FILTER_NEAREST;
                  CHECK(vkCreateSampler(device, &ni, NULL, &nearest));
               }
               dii[e].sampler = nearest;
            }
         }
         if (b->type == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE ||
             b->type == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER) {
            const char *v = env_sb("FSRUN_TEX_FORMAT", b->set, b->binding);
            VkFormat f = b->depth ? VK_FORMAT_D32_SFLOAT
                         : v ? strtoul(v, NULL, 10) : VK_FORMAT_R16G16B16A16_SFLOAT;
            v = env_sb("FSRUN_TEX_MODE", b->set, b->binding);
            uint32_t mode = v ? strtoul(v, NULL, 10) : b->depth ? 2 : 0;
            /* Cube: six square faces of 256; arrays: four layers. Every layer gets the same texels. */
            const int cube = b->dim == 3;
            const int volume = b->dim == 2;
            const uint32_t layers = (cube ? 6 : 1) * (b->arrayed ? (cube ? 2 : 4) : 1);
            const VkImageViewType vtype = volume ? VK_IMAGE_VIEW_TYPE_3D
               : cube ? (b->arrayed ? VK_IMAGE_VIEW_TYPE_CUBE_ARRAY : VK_IMAGE_VIEW_TYPE_CUBE)
                      : (b->arrayed ? VK_IMAGE_VIEW_TYPE_2D_ARRAY : VK_IMAGE_VIEW_TYPE_2D);
            const VkImageAspectFlags aspect = f == VK_FORMAT_D32_SFLOAT ? VK_IMAGE_ASPECT_DEPTH_BIT
                                                                        : VK_IMAGE_ASPECT_COLOR_BIT;
            const uint32_t bc = bc_block_bytes(f);
            if (!bytes_per_texel(f) && !bc) { fprintf(stderr, "binding %u: format %d unsupported\n", b->binding, f); return 1; }
            VkImage image;
            const int target = compute && b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            uint32_t tw = target ? w : cube ? 256 : tex_w, th = target ? h : cube ? 256 : tex_h;
            uint32_t td = 1;
            const char *extent = env_sb("FSRUN_TEX_SIZE", b->set, b->binding);
            const char *file = env_sb("FSRUN_TEX_FILE", b->set, b->binding);
            const char *first = env_sb("FSRUN_FIRST_LAYER", b->set, b->binding);
            const int repeat_layer = first && !strcmp(first, "1");
            const char *storage = env_sb("FSRUN_TEX_STORAGE", b->set, b->binding);
            const VkImageUsageFlags extra = storage && atoi(storage) ? VK_IMAGE_USAGE_STORAGE_BIT : 0;
            if (repeat_layer && (!file || cube || !b->arrayed || b->type != VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE || extra)) {
               fprintf(stderr, "set %u binding %u: FSRUN_FIRST_LAYER needs a file-backed sampled 2D array\n",
                       b->set, b->binding);
               return 2;
            }
            if (f == VK_FORMAT_D32_SFLOAT && (extra || b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE)) {
               fprintf(stderr, "set %u binding %u: depth storage images unsupported\n", b->set, b->binding);
               return 2;
            }
            if (volume && (!extent || !file || bc || extra || f == VK_FORMAT_D32_SFLOAT)) {
               fprintf(stderr, "set %u binding %u: 3D sampling requires WxHxD and uncompressed colour texels\n",
                       b->set, b->binding);
               return 2;
            }
            const uint32_t max_dim = volume ? props.limits.maxImageDimension3D : props.limits.maxImageDimension2D;
            if ((extent && (cube || !parse_extent(extent, &tw, &th, volume ? &td : NULL))) ||
                tw > max_dim || th > max_dim || td > max_dim ||
                (volume && tw > SIZE_MAX / th / td / bytes_per_texel(f)) ||
                (bc && (tw % 4 || th % 4)) ||
                (file && ((layers != 1 && !repeat_layer) || b->count != 1))) {
               fprintf(stderr, "set %u binding %u: invalid image size or raw image shape\n", b->set, b->binding);
               return 2;
            }
            if (!file && !target && (f == VK_FORMAT_R8_UNORM || f == VK_FORMAT_R8G8B8A8_SNORM ||
                                      f == VK_FORMAT_R16G16B16A16_SNORM ||
                                      f == VK_FORMAT_B10G11R11_UFLOAT_PACK32 ||
                                      f == VK_FORMAT_E5B9G9R9_UFLOAT_PACK32 ||
                                      f == VK_FORMAT_R32G32_UINT)) {
               fprintf(stderr, "set %u binding %u: format %u requires raw texels\n", b->set, b->binding, f);
               return 2;
            }
            IMAGE_EX(image, dii[e].imageView, f, tw, th, td,
                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT |
                  extra |
                  (b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                      ? VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
                  layers, cube ? VK_IMAGE_CREATE_CUBE_COMPATIBLE_BIT : 0, vtype, aspect, VK_SAMPLE_COUNT_1_BIT);
            if (target && !out_image) {
               char key[32];
               snprintf(key, sizeof(key), "s%ub%u", b->set, b->binding);
               if (!output || !strcmp(output, key)) {
                  out_image = image;
                  out_format = f;
                  out_w = tw;
                  out_h = th;
               }
            }
            const VkDeviceSize layer_bytes = bc ? (VkDeviceSize)(tw / 4) * (th / 4) * bc
                                                : (VkDeviceSize)tw * th * td * bytes_per_texel(f);
            BUFFER(staging, texels, layer_bytes * layers, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
            uint32_t seed = b->binding + e + (only_set ? 0 : 16 * b->set);
            if (file) {
               size_t size;
               void *src = read_file(file, &size);
               if (size != layer_bytes) {
                  fprintf(stderr, "%s: expected %llu bytes, got %zu\n", file, (unsigned long long)layer_bytes, size);
                  free(src);
                  return 2;
               }
               memcpy(texels, src, size);
               free(src);
            } else if (bc)
               fill_bc(texels, f, tw, th, seed);
            else
               fill(texels, f, tw, th, seed, mode);
            for (uint32_t l = 1; l < layers; l++)
               memcpy(texels + l * layer_bytes, texels, layer_bytes);
            VkImageMemoryBarrier to_dst = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
               .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT, .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED,
               .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
               .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
               .image = image, .subresourceRange = {aspect, 0, 1, 0, layers}};
            vkCmdPipelineBarrier(cmds[0], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0, 0, NULL, 0, NULL, 1, &to_dst);
            VkBufferImageCopy region = {.imageSubresource = {aspect, 0, 0, layers},
               .imageExtent = {tw, th, td}};
            vkCmdCopyBufferToImage(cmds[0], staging, image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
            VkImageMemoryBarrier to_read = to_dst;
            to_read.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
            to_read.dstAccessMask = VK_ACCESS_SHADER_READ_BIT | (target ? VK_ACCESS_SHADER_WRITE_BIT : 0);
            to_read.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            to_read.newLayout = b->type == VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                   ? VK_IMAGE_LAYOUT_GENERAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
            vkCmdPipelineBarrier(cmds[0], VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 shader_stage, 0, 0, NULL, 0, NULL, 1, &to_read);
            dii[e].imageLayout = to_read.newLayout;
         } else if (b->type != VK_DESCRIPTOR_TYPE_SAMPLER) {
            size_t file_size = 0;
            const char *ssbo = b->type == VK_DESCRIPTOR_TYPE_STORAGE_BUFFER
               ? env_sb("FSRUN_SSBO", b->set, b->binding) : NULL;
            const char *path = ssbo ? ssbo : env_sb("FSRUN_UBO", b->set, b->binding);
            uint8_t *data = path ? read_file(path, &file_size) : NULL;
            if (ssbo && !file_size) { fprintf(stderr, "Empty storage buffer\n"); return 1; }
            VkDeviceSize ssbo_bytes = file_size;
            if (ssbo_range) {
               char *end;
               errno = 0;
               ssbo_bytes = strtoull(ssbo_range, &end, 10);
               if (*ssbo_range < '0' || *ssbo_range > '9' || *end || errno || !ssbo_bytes ||
                   ssbo_bytes > file_size || ssbo_bytes > props.limits.maxStorageBufferRange) {
                  fprintf(stderr, "FSRUN_SSBO_RANGE at set %u binding %u must be positive and "
                          "within the file size and device limit\n", b->set, b->binding);
                  return 2;
               }
            }
            VkDeviceSize size = b->size > file_size ? b->size : file_size;
            if (size < 256) size = 256;
            const int ubo = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER ||
                            b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            const VkDeviceSize lead = b->type == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC ? dyn_off : 0;
            BUFFER(buffer, mapped, size + lead, ubo
                      ? VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT : VK_BUFFER_USAGE_STORAGE_BUFFER_BIT);
            memset(mapped, 0xa5, lead);
            memset(mapped + lead, 0, size);
            if (data) memcpy(mapped + lead, data, file_size);
            if (rebind) {
               BUFFER(other, other_map, size, VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT);
               memcpy(other_map, mapped, size);
               other_map[0] ^= 1;
               alternate_info = (VkDescriptorBufferInfo){other, 0, VK_WHOLE_SIZE};
            }
            if (ssbo && compute) {
               char key[32];
               snprintf(key, sizeof(key), "s%ub%u", b->set, b->binding);
               const char *reset = env_sb("FSRUN_RESET", b->set, b->binding);
               if ((reset || (output && !strcmp(output, key))) && b->count != 1) {
                  fprintf(stderr, "SSBO array readback/reset unsupported: %s\n", key);
                  return 2;
               }
               if (reset && atoi(reset))
                  resets[reset_count++] = (struct reset_buffer){mapped, data, file_size};
               if (output && !strcmp(output, key)) {
                  out_ssbo = mapped;
                  out_ssbo_bytes = file_size;
               }
            }
            const char *range = env_sb("FSRUN_UBO_RANGE", b->set, b->binding);
            if (!range)
               range = getenv("FSRUN_UBO_RANGE");
            dbi[e] = (VkDescriptorBufferInfo){buffer, 0,
               ubo && range ? strtoull(range, NULL, 10)
               : ssbo ? ssbo_bytes : lead ? size : VK_WHOLE_SIZE};
         }
      }
      VkWriteDescriptorSet wds = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstSet = sets[b->set],
         .dstBinding = b->binding, .descriptorCount = b->count, .descriptorType = b->type,
         .pImageInfo = dii, .pBufferInfo = dbi};
      vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);
      if (rebind) {
         wds.dstSet = alternate;
         wds.pBufferInfo = &alternate_info;
         vkUpdateDescriptorSets(device, 1, &wds, 0, NULL);
      }
      free(dii);
      free(dbi);
   }
   if (output && (!compute || (!out_image && !out_ssbo))) {
      fprintf(stderr, "FSRUN_OUTPUT: missing compute storage image or file-backed SSBO %s\n", output);
      return 2;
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
       .stage = VK_SHADER_STAGE_VERTEX_BIT, .module = vs, .pName = vs_entry ? vs_entry : "main"},
      {.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
       .stage = VK_SHADER_STAGE_FRAGMENT_BIT, .module = fs, .pName = entry}};
   VkBuffer vertex_buffer = VK_NULL_HANDLE;
   VkPipelineVertexInputStateCreateInfo vis = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
   if (vertex_file) {
      if (vertex_binding.stride > props.limits.maxVertexInputBindingStride) {
         fprintf(stderr, "Vertex stride exceeds maxVertexInputBindingStride\n");
         return 2;
      }
      const VkDeviceSize bytes = (VkDeviceSize)vertices * vertex_binding.stride;
      FILE *file = fopen(vertex_file, "rb");
      if (!file) { perror(vertex_file); return 1; }
      if (bytes > SIZE_MAX || fseeko(file, 0, SEEK_END) ||
          (VkDeviceSize)ftello(file) != bytes || fseeko(file, 0, SEEK_SET)) {
         fprintf(stderr, "FSRUN_VERTEX_FILE must contain exactly %u vertices of %u bytes each\n",
                 vertices, vertex_binding.stride);
         fclose(file);
         return 2;
      }
      BUFFER(buffer, mapped, bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT);
      if (fread(mapped, 1, bytes, file) != bytes || fgetc(file) != EOF || ferror(file)) {
         fprintf(stderr, "Cannot read exact vertex data from %s\n", vertex_file);
         fclose(file);
         return 1;
      }
      fclose(file);
      vertex_buffer = buffer;
      vis.vertexBindingDescriptionCount = 1;
      vis.pVertexBindingDescriptions = &vertex_binding;
      vis.vertexAttributeDescriptionCount = attr_count;
      vis.pVertexAttributeDescriptions = attrs;
   }
   VkBuffer index_buffer = VK_NULL_HANDLE;
   uint32_t index_count = 0;
   if (index_file) {
      const unsigned width = idx16 ? 2 : 4;
      FILE *file = fopen(index_file, "rb");
      if (!file) { perror(index_file); return 1; }
      off_t bytes = fseeko(file, 0, SEEK_END) ? -1 : ftello(file);
      if (bytes <= 0 || (uint64_t)bytes > SIZE_MAX || bytes % (3 * width) ||
          bytes / width > UINT32_MAX || fseeko(file, 0, SEEK_SET)) {
         fprintf(stderr, "Index data must contain complete triangles with a 32-bit draw count\n");
         fclose(file);
         return 2;
      }
      index_count = bytes / width;
      BUFFER(buffer, mapped, (size_t)bytes, VK_BUFFER_USAGE_INDEX_BUFFER_BIT);
      if (fread(mapped, 1, bytes, file) != (size_t)bytes || fgetc(file) != EOF || ferror(file)) {
         fprintf(stderr, "Cannot read exact index data from %s\n", index_file);
         fclose(file);
         return 1;
      }
      fclose(file);
      for (uint32_t i = 0; i < index_count; i++) {
         uint32_t v = idx16 ? ((const uint16_t *)mapped)[i] : ((const uint32_t *)mapped)[i];
         if (v >= vertices || v > props.limits.maxDrawIndexedIndexValue) {
            fprintf(stderr, "Index %u at element %u exceeds the vertex or device limit\n", v, i);
            return 2;
         }
      }
      index_buffer = buffer;
   }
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
      .rasterizationSamples = samples};
   VkPipelineColorBlendStateCreateInfo cbs = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO,
      .attachmentCount = n_rt, .pAttachments = cba};
   VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
   VkPipelineDynamicStateCreateInfo ds = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO,
      .dynamicStateCount = 2, .pDynamicStates = dyn};
   VkPipelineDepthStencilStateCreateInfo dss = {
      .sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO,
      .depthTestEnable = VK_TRUE, .depthWriteEnable = VK_TRUE,
      .depthCompareOp = reverse_z ? VK_COMPARE_OP_GREATER_OR_EQUAL : VK_COMPARE_OP_LESS_OR_EQUAL,
      .maxDepthBounds = 1.0f};
   VkGraphicsPipelineCreateInfo gpi = {.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO,
      .stageCount = 2, .pStages = stages, .pVertexInputState = &vis,
      .pInputAssemblyState = &ias, .pViewportState = &vps, .pRasterizationState = &rs,
      .pMultisampleState = &ms, .pColorBlendState = &cbs, .pDynamicState = &ds,
      .pDepthStencilState = with_depth ? &dss : NULL,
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

   if (compile_only) {
      /* Nothing has been submitted: the pipeline is compiled and that is all. */
      void (*snapshot)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "mali_g2_trace_snapshot");
      if (snapshot)
         snapshot();
      printf("FSRUN_RESULT compile_only=1 bindings=%u sets=%u push=%u\n", n_bindings, n_sets, push_size);
      return 0;
   }

   /* Frame commands. */
   VkViewport vp = {0, 0, (float)w, (float)h, dsclear ? 0.5f : 0, dsclear ? 0.5f : 1};
   const VkClearAttachment ds_att = {.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT,
      .clearValue.depthStencil.depth = ds_depth};
   const VkClearRect ds_rect = {.rect = {{0, 0}, {ds_width, h}}, .baseArrayLayer = 0, .layerCount = 1};
   const uint32_t cclear = !compute && getenv("FSRUN_CCLEAR") ? strtoul(getenv("FSRUN_CCLEAR"), NULL, 10) : 0;
   const VkClearAttachment c_att = {.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .colorAttachment = 0,
      .clearValue.color.float32 = {0.25f, 0.5f, 0.75f, 1.0f}};
   const VkClearRect c_rect = {.rect = {{0, 0}, {w, h}}, .baseArrayLayer = 0, .layerCount = 1};
   const VkRect2D sc_right = {{(int32_t)(w / 2), 0}, {w - w / 2, h}};
   VkRect2D sc = {{0, 0}, {w, h}};
   VkBuffer dispatch_buffer = VK_NULL_HANDLE;
   if (indirect) {
      const VkDispatchIndirectCommand args = {gx, gy, 1};
      BUFFER(buffer, mapped, sizeof(args), VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT);
      memcpy(mapped, &args, sizeof(args));
      dispatch_buffer = buffer;
   }
   CHECK(vkBeginCommandBuffer(cmds[1], &cbbi));
   if (vertex_file) {
      DLOAD(vkCmdBindVertexBuffers);
      const VkDeviceSize offset = 0;
      vkCmdBindVertexBuffers(cmds[1], 0, 1, &vertex_buffer, &offset);
   }
   if (index_file)
      vkCmdBindIndexBuffer(cmds[1], index_buffer, 0, idx16 ? VK_INDEX_TYPE_UINT16 : VK_INDEX_TYPE_UINT32);
   for (uint32_t p = 0; p < passes && compute; p++) {
      if (p) {
         const VkMemoryBarrier order = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT};
         vkCmdPipelineBarrier(cmds[1], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                              VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0,
                              1, &order, 0, NULL, 0, NULL);
      }
      vkCmdBindPipeline(cmds[1], bind_point, pipeline);
      for (uint32_t s = 0; s <= max_set; s++)
         if (set_bindings[s])
            vkCmdBindDescriptorSets(cmds[1], bind_point, layout, s, 1, &sets[s], set_dyn[s], dyn_offs);
      if (push_size)
         vkCmdPushConstants(cmds[1], layout, stage, 0, push_size, push);
      if (indirect)
         vkCmdDispatchIndirect(cmds[1], dispatch_buffer, 0);
      else
         vkCmdDispatch(cmds[1], gx ? gx : (w + local[0] - 1) / local[0],
                       gy ? gy : (h + local[1] - 1) / local[1], 1);
   }
   const int ordered = getenv("FSRUN_ORDERED") && atoi(getenv("FSRUN_ORDERED"));
   uint32_t next_set = 0;
   for (uint32_t p = 0; p < passes && !compute; p++) {
      if (p && ordered) {
         const VkMemoryBarrier order = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT};
         vkCmdPipelineBarrier(cmds[1], VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                              VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                              1, &order, 0, NULL, 0, NULL);
      }
      VkClearValue clears[MAX_RT + 1];
      memset(clears, 0, sizeof(clears));
      clears[n_rt].depthStencil.depth = reverse_z ? 0.0f : 1.0f;
      VkRenderPassBeginInfo rbi = {.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
         .renderPass = rp, .framebuffer = fb, .renderArea = sc,
         .clearValueCount = with_depth || dsclear || cclear || blend ? n_rt + 1 : 0, .pClearValues = clears};
      vkCmdBeginRenderPass(cmds[1], &rbi, VK_SUBPASS_CONTENTS_INLINE);
      vkCmdBindPipeline(cmds[1], VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
      for (uint32_t s = 0; s <= max_set; s++)
         if (set_bindings[s] && !rebind)
            vkCmdBindDescriptorSets(cmds[1], VK_PIPELINE_BIND_POINT_GRAPHICS, layout, s, 1, &sets[s], set_dyn[s], dyn_offs);
      vkCmdSetViewport(cmds[1], 0, 1, &vp);
      vkCmdSetScissor(cmds[1], 0, 1, cclear ? &sc_right : &sc);
      if (push_size)
         vkCmdPushConstants(cmds[1], layout, stage, 0, push_size, push);
      if (cclear == 1 || cclear == 2)
         vkCmdClearAttachments(cmds[1], 1, &c_att, 1, &c_rect);
      if (dsclear == 1)
         vkCmdClearAttachments(cmds[1], 1, &ds_att, 1, &ds_rect);
      struct timespec before, after;
      const unsigned start_khz = khz ? read_khz(khz) : 0;
      if (record && clock_gettime(CLOCK_THREAD_CPUTIME_ID, &before)) {
         perror("clock_gettime");
         return 1;
      }
      for (uint32_t d = 0; d < (draws ? draws : 1); d++) {
         if (rebind)
            vkCmdBindDescriptorSets(cmds[1], bind_point, layout, max_set, 1,
                                    next_set++ & 1 ? &alternate : &sets[max_set], 0, NULL);
         if (index_file)
            vkCmdDrawIndexed(cmds[1], index_count, instances, 0, 0, 0);
         else
            vkCmdDraw(cmds[1], vertices, instances, 0, 0);
      }
      if (record) {
         if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &after)) {
            perror("clock_gettime");
            return 1;
         }
         const unsigned end_khz = khz ? read_khz(khz) : 0;
         printf("FSRUN_RECORD pass=%u draws=%u thread_ns=%lld start_khz=%u end_khz=%u\n",
                p, draws ? draws : 1,
                (after.tv_sec - before.tv_sec) * 1000000000LL + after.tv_nsec - before.tv_nsec,
                start_khz, end_khz);
      }
      if (dsclear == 2)
         vkCmdClearAttachments(cmds[1], 1, &ds_att, 1, &ds_rect);
      if (cclear == 3)
         vkCmdClearAttachments(cmds[1], 1, &c_att, 1, &c_rect);
      vkCmdEndRenderPass(cmds[1]);
   }
   CHECK(vkEndCommandBuffer(cmds[1]));
   if (khz)
      fclose(khz);
   if (record)
      return 0;

   const VkDeviceSize rt_bytes = all_rt ? total_bytes :
                                 out_image ? (VkDeviceSize)out_w * out_h * bytes_per_texel(out_format)
                                           : out_ssbo_bytes;
   BUFFER(readback, pixels, out_image ? rt_bytes : 4, VK_BUFFER_USAGE_TRANSFER_DST_BIT);
   CHECK(vkBeginCommandBuffer(cmds[2], &cbbi));
   if (out_ssbo) {
      pixels = out_ssbo;
      VkMemoryBarrier host = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT, .dstAccessMask = VK_ACCESS_HOST_READ_BIT};
      vkCmdPipelineBarrier(cmds[2], VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                           0, 1, &host, 0, NULL, 0, NULL);
   } else if (rt_bytes) {
      VkMemoryBarrier to_copy = {.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
         .srcAccessMask = compute ? VK_ACCESS_SHADER_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
         .dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT};
      vkCmdPipelineBarrier(cmds[2], compute ? VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT
                                            : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                           VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &to_copy, 0, NULL, 0, NULL);
      if (samples != VK_SAMPLE_COUNT_1_BIT) {
         VkImage resolved;
         VkImageView resolved_view;
         IMAGE(resolved, resolved_view, out_format, out_w, out_h,
               VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_SAMPLE_COUNT_1_BIT);
         VkImageMemoryBarrier dst = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = resolved, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
         vkCmdPipelineBarrier(cmds[2], VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 0, NULL, 0, NULL, 1, &dst);
         VkImageResolve resolve = {.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
            .dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .extent = {out_w, out_h, 1}};
         vkCmdResolveImage(cmds[2], out_image, VK_IMAGE_LAYOUT_GENERAL, resolved, VK_IMAGE_LAYOUT_GENERAL, 1, &resolve);
         to_copy.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
         vkCmdPipelineBarrier(cmds[2], VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                              0, 1, &to_copy, 0, NULL, 0, NULL);
         out_image = resolved;
      }
      VkBufferImageCopy region = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
         .imageExtent = {out_w, out_h, 1}};
      for (uint32_t i = 0; i < (all_rt ? n_rt : 1); i++) {
         region.bufferOffset = offsets[i];
         vkCmdCopyImageToBuffer(cmds[2], all_rt ? rt[i] : out_image, VK_IMAGE_LAYOUT_GENERAL,
                                readback, 1, &region);
      }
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
   if (stream) {
      puts("FSRUN_READY");
      fflush(stdout);
   }
   do {
      if (stream) {
         char line[8];
         if (!fgets(line, sizeof(line), stdin))
            return ferror(stdin) ? 1 : 0;
         if (strcmp(line, "run\n")) {
            fprintf(stderr, "Expected run on stdin\n");
            return 2;
         }
      }
      struct timespec start = {0}, end = {0};
      for (uint32_t f = 0; f < frames + 2; f++) {
         if (f >= (stream ? 1u : 2u) && f <= frames)
            for (unsigned j = 0; j < reset_count; j++)
               memcpy(resets[j].dst, resets[j].src, resets[j].bytes);
         /* f == 0: setup; 1..frames: the shader; frames + 1: readback. */
         VkCommandBuffer cmd = cmds[f == 0 ? 0 : f <= frames ? 1 : 2];
         VkSubmitInfo si = {.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .commandBufferCount = 1,
            .pCommandBuffers = &cmd};
         struct timespec t0, t1;
         if (window && f == 1 && clock_gettime(CLOCK_MONOTONIC_RAW, &start)) {
            perror("CLOCK_MONOTONIC_RAW");
            return 1;
         }
         clock_gettime(CLOCK_MONOTONIC, &t0);
         CHECK(vkQueueSubmit(queue, 1, &si, fence));
         CHECK(vkWaitForFences(device, 1, &fence, VK_TRUE, UINT64_C(60000000000)));
         clock_gettime(CLOCK_MONOTONIC, &t1);
         if (window && f == frames && clock_gettime(CLOCK_MONOTONIC_RAW, &end)) {
            perror("CLOCK_MONOTONIC_RAW");
            return 1;
         }
         CHECK(vkResetFences(device, 1, &fence));
         if (f >= 1 && f <= frames)
            times[f - 1] = (double)(t1.tv_sec - t0.tv_sec) * 1e6 + (double)(t1.tv_nsec - t0.tv_nsec) / 1e3;
      }
      /* Under libtrace_ioctl.so: dump the driver's mappings now that the pipeline has been used. */
      void (*trace_snapshot)(void) = (void (*)(void))dlsym(RTLD_DEFAULT, "mali_g2_trace_snapshot");
      if (trace_snapshot)
         trace_snapshot();
      double first = times[0];
      if (window)
         printf("FSRUN_WINDOW start_ns=%llu end_ns=%llu\n",
                start.tv_sec * 1000000000ULL + start.tv_nsec,
                end.tv_sec * 1000000000ULL + end.tv_nsec);
      qsort(times, frames, sizeof(*times), compare_double);
      uint64_t hash = UINT64_C(0xcbf29ce484222325);
      uint64_t zero_bytes = 0;
      for (VkDeviceSize off = 0; off < rt_bytes;) {
         uint8_t chunk[8192];
         size_t bytes = rt_bytes - off < sizeof(chunk) ? rt_bytes - off : sizeof(chunk);
         memcpy(chunk, pixels + off, bytes);
         for (size_t i = 0; i < bytes; i++) {
            hash = (hash ^ chunk[i]) * UINT64_C(0x100000001b3);
            zero_bytes += chunk[i] == 0;
         }
         off += bytes;
      }
      if (getenv("FSRUN_DUMP") && rt_bytes) {
         FILE *out = fopen(getenv("FSRUN_DUMP"), "wb");
         if (!out || fwrite(pixels, 1, rt_bytes, out) != rt_bytes) { perror("FSRUN_DUMP"); return 1; }
         fclose(out);
      }
      printf("FSRUN_RESULT dev=%s entry=%s %ux%u rt=%u bindings=%u push=%u frames=%u passes=%u "
             "first_us=%.0f frame_us=%.0f min_us=%.0f hash=%016llx zero=%llu/%llu\n", props.deviceName,
             entry, w, h, compute ? 0 : n_rt, n_bindings, push_size, frames, passes, first,
             times[frames / 2], times[0], (unsigned long long)hash, (unsigned long long)zero_bytes,
             (unsigned long long)rt_bytes);
      if (stream && fflush(stdout))
         return 1;
   } while (stream);
   return 0;
}
