#version 450
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require

// The tail every pixel shader translated by Lost Odyssey Recomp ends with (alpha test, colour
// clamp, two debug overrides), reading its flags the way the game does: the address arrives as
// two 32-bit push-constant words and the offset is added to the low word. For vulkan_tiles with
// MALI_G2_TILES_BDA=1 MALI_G2_TILES_UBO_FILL=1: the block then holds 1000.0 + word index, so
// xeFlags (word 51) has bits 0, 1, 2, 4 and 5 clear and the colour passes through unchanged.
// -DXE_DEPTH also writes gl_FragDepth, as the game's shadow-map shader does. -DXE_PLAIN leaves
// the tail out (the control to time against). -DXE_HEAVY=N puts N rounds of arithmetic in front
// of the tail, so the shader core is busy issuing instructions the way it is in the game's big
// passes; without it the tail's instructions fit into idle issue slots and cost nothing.
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer U1 { uint v; };
layout(buffer_reference, std430, buffer_reference_align = 4) readonly buffer F4 { vec4 v; };
layout(push_constant) uniform PC { layout(offset = 8) uvec2 shared_words; } pc;
layout(binding = 2) uniform sampler2D tex;
layout(location = 0) out vec4 color;

uint64_t xeShared(uint offset)
{
   return uint64_t(pc.shared_words.x + offset) | (uint64_t(pc.shared_words.y) << 32u);
}
#define xeFlags     U1(xeShared(204u)).v
#define xeAlphaTest F4(xeShared(208u)).v
#define xeColorMax  F4(xeShared(224u)).v

void main()
{
   vec4 i15 = vec4(gl_FragCoord.xy, 0.5, 1.0);
   vec4 oC0 = texelFetch(tex, ivec2(gl_FragCoord.xy), 0);
#ifdef XE_HEAVY
   for (int k = 0; k < XE_HEAVY; k++)
      oC0 = fract(oC0 * 1.37 + oC0.yzwx * 0.61 + 0.123);
#endif
#ifdef XE_DEPTH
#ifdef XE_PLAIN
   float depth = clamp(gl_FragCoord.z, 0.0, 1.0);
#else
   float depth = clamp(gl_FragCoord.z * xeAlphaTest.z + xeAlphaTest.w, 0.0, 1.0);
#endif
#endif
#ifndef XE_PLAIN
   if ((xeFlags & 1u) != 0u) {
      bool pass = true;
      uint func = uint(xeAlphaTest.y);
      float a = oC0.w, ref = xeAlphaTest.x;
      if (func == 0u) pass = false; else if (func == 1u) pass = a < ref; else if (func == 2u) pass = a == ref;
      else if (func == 3u) pass = a <= ref; else if (func == 4u) pass = a > ref; else if (func == 5u) pass = a != ref;
      else if (func == 6u) pass = a >= ref;
      if (!pass) discard;
   }
   oC0 = clamp(oC0, ((xeFlags & 32u) != 0u) ? -xeColorMax : vec4(0.0), xeColorMax);
   if ((xeFlags & 16u) != 0u) oC0 = vec4(0.0, 0.0, 0.0, 1.0);
   if ((xeFlags & 2u) != 0u)
      oC0 = (xeFlags & 4u) != 0u
         ? (i15.w > 0.0 ? vec4(clamp(i15.x / i15.w * 0.5 + 0.5, 0.0, 1.0), clamp(i15.y / i15.w * 0.5 + 0.5, 0.0, 1.0),
                               clamp(i15.z / i15.w, 0.0, 1.0), 1.0) : vec4(1.0))
         : vec4(1.0, 0.0, 1.0, 1.0);
#endif
   color = oC0;
#ifdef XE_DEPTH
   gl_FragDepth = depth;
#endif
}
