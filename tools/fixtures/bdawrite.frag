#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

// vulkan_bdawrite: v0 (offset 0) and v32 (offset 32) are read unconditionally, v16 (offset 16,
// between them) only when pc.flag is set. -DOUTSIDE reads offset 48 in the branch instead, past
// the last byte read unconditionally.
#ifdef OUTSIDE
#define BRANCH_OFFSET 48
#else
#define BRANCH_OFFSET 16
#endif
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Block {
   vec4 value;
};
#ifdef PILOT
// -DPILOT (PAN_G2_PILOT): integer tests on the four words at offset 48 and on pc.key, one of
// every form the pilot program has an operation for. z = the tests packed into a number,
// w = a sum that takes one branch per test. Both stay below 2048, exact in a half float.
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer Words {
   uvec4 w;
};
layout(push_constant) uniform PC { uint64_t base; uint flag; uint key; } pc;
#else
layout(push_constant) uniform PC { uint64_t base; uint flag; } pc;
#endif
layout(location = 0) out vec4 color;

void main()
{
   vec4 v0 = Block(pc.base).value;
   vec4 v32 = Block(pc.base + uint64_t(32)).value;
   vec4 sum = v0 + v32;
   if (pc.flag != 0u)
      sum += Block(pc.base + uint64_t(BRANCH_OFFSET)).value;
#ifdef PILOT
   uvec4 w = Words(pc.base + uint64_t(48)).w;
   uint k = pc.key;
   bool c0 = ((w.x >> 3) & 3u) == 3u;
   bool c1 = ((w.x >> 8) & 7u) == 5u;
   bool c2 = (w.y & 0xffu) < 37u;
   bool c3 = ((w.y | k) & 0x00100000u) != 0u;
   bool c4 = ((w.z + k) & 0x10u) != 0u;
   bool c5 = ((w.z - w.w) >> 31) == 1u;
   bool c6 = (~w.w & 0xf0u) == 0x30u;
   bool c7 = (((w.x << 5) ^ w.y) & 0x4000u) != 0u;
   bool c8 = int(w.x & 0xffffu) < int(w.y & 0xffffu);
   bool c9 = ((c0 ? w.z : w.w) & 1u) != 0u;
   bool c10 = (w.w & 0xfffu) >= (k & 0xfffu);
   bool c11 = ((k >> 4) & 3u) == 2u;
   bool c12 = (c2 && !c6) || c5;
   uint mask = uint(c0) | (uint(c1) << 1) | (uint(c2) << 2) | (uint(c3) << 3) |
               (uint(c4) << 4) | (uint(c5) << 5) | (uint(c6) << 6) | (uint(c7) << 7) |
               (uint(c8) << 8) | (uint(c9) << 9) | (uint(c10) << 10);
   float acc = 0.0;
   if (c1) acc += 1.0;
   if (c2) acc += 2.0;
   if (c3) acc += 4.0;
   if (c4) acc += 8.0;
   if (c5) acc += 16.0;
   if (c6) acc += 32.0;
   if (c7) acc += 64.0;
   if (c8) acc += 128.0;
   if (c9) acc += 256.0;
   if (c11) acc += 512.0;
   if (c12) acc += 1024.0;
   color = vec4(sum.xy, float(mask), acc);
#else
   color = sum;
#endif
}
