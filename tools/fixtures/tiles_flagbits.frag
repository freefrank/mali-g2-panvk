#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

// Branches and selects on single bits of a uniform word and of a per-pixel word, with the bit
// in the high half, the low half, set and clear. For vulkan_tiles with MALI_G2_TILES_BDA=1
// MALI_G2_TILES_UBO_FILL=1 (word 51 of the block is 1051.0f = 0x44836000). Every step is
// integer arithmetic and the result leaves as four bytes, so the image must be the same on any
// correct driver and with any compiler switch: compare MALI_G2_TILES_DUMP_RENDER files.
// PAN_G2_ISEL bit 0 makes these ifs branch on the masked word itself, all 32 bits of it.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer U1 { uint v; };
layout(push_constant) uniform PC { layout(offset = 8) uvec2 shared_words; } pc;
layout(binding = 2) uniform sampler2D tex;
layout(location = 0) out vec4 color;

#define STEP(k) { acc = acc * 1664525u + k; acc ^= acc >> 13; acc *= 0x5bd1e995u; acc ^= acc << 7; \
                  acc += k * 3u; acc ^= acc >> 11; acc *= 9u; acc ^= acc << 5; }

void main()
{
   uint f = U1(uint64_t(pc.shared_words.x + 204u) | (uint64_t(pc.shared_words.y) << 32u)).v;
   uint g = floatBitsToUint(gl_FragCoord.x);
   uint acc = g ^ (floatBitsToUint(gl_FragCoord.y) * 2654435761u);

   if ((f & 0x00800000u) != 0u) STEP(1u) else STEP(2u)    // high half, set
   if ((f & 0x00100000u) != 0u) STEP(3u) else STEP(4u)    // high half, clear
   if ((f & 0x00002000u) == 0u) STEP(5u) else STEP(6u)    // low half, set
   if ((f & 0x00010000u) == 0u) STEP(7u) else STEP(8u)    // high half, set
   if ((f & 0x00000001u) != 0u) STEP(9u) else STEP(10u)   // low half, clear
   if ((g & 0x00800000u) != 0u) STEP(11u) else STEP(12u)  // per pixel, high half
   if ((g & 0x00008000u) == 0u) STEP(13u) else STEP(14u)  // per pixel, low half

   // Small masks on a per-pixel word. Each is a byte or a half of a constant in the table;
   // PAN_G2_ISEL bit 10 reads it from there in place of a MOV.
   uint h = uint(gl_FragCoord.x) * 37u + uint(gl_FragCoord.y) * 101u + (g >> 9);
   acc += (h & 0x1fu) * 3u + (h & 0x60u) + (h & 0x7fu) * 5u + (h & 0x2000u) + (h & 0x100u) * 7u +
          (h & 0x3c00u);
   if ((h & 0x4u) != 0u) STEP(15u) else STEP(16u)
   if ((h & 0x10u) == 0u) STEP(17u) else STEP(18u)
   if ((h & 0x40u) != 0u) STEP(19u) else STEP(20u)

   uvec4 v = uvec4(acc, acc >> 8, acc >> 16, acc >> 24) & 0xffu;
   if ((f & 0x00400000u) != 0u) v = uvec4(1u, 2u, 3u, 4u);          // clear: four selects, one test
   if ((f & 0x00020000u) != 0u) v = v.yxwz;                         // set
   if ((g & 0x00400000u) != 0u) v = v.zwxy ^ uvec4(0x55u);          // per pixel
   color = vec4(v) / 255.0;
}
