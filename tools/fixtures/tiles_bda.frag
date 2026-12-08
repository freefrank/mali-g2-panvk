#version 450
// tiles_ubo.frag, but the constants are read like Xenia/DXC RawBufferLoad: through a 64-bit
// device address in a push constant (MALI_G2_TILES_BDA=1 puts the uniform buffer's address at
// push offset 8). Same expected colours as tiles_tint/tiles_ubo.
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require
#ifndef BDA_N
#define BDA_N 16
#endif
layout(buffer_reference, std430, buffer_reference_align = 16) readonly buffer V4 { vec4 v; };
layout(push_constant) uniform PC { layout(offset = 8) uint64_t base; } pc;
layout(binding = 2) uniform sampler2D tex;
layout(location = 0) out vec4 color;
void main() {
   vec4 c = texelFetch(tex, ivec2(gl_FragCoord.xy), 0);
   vec4 tint = V4(pc.base).v;
   vec4 acc = vec4(0.0);
   for (int i = 0; i < BDA_N; i++)
      acc += V4(pc.base + uint64_t(16 * (i + 1))).v * c.gbar;
   color = vec4(mix(c.rgb, tint.rgb + acc.rgb, tint.a + acc.a), c.a);
}
