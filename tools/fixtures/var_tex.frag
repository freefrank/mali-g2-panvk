#version 450

// Compile with -DCASE=0 through 8. Use var_tex.vert for all cases.
// export FSRUN_VS=uv.spv FSRUN_TEX_FORMAT_b0=37 FSRUN_TEX_SIZE_b0=109x67
// ./vulkan_fsrun "$lib" case.spv 127 73 1 37
#ifndef CASE
#define CASE 0
#endif

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) in vec2 uv;
#if CASE == 7 || CASE == 8
layout(location = 1) in vec2 rotated;
#endif
layout(location = 0) out vec4 color;

void main()
{
#if CASE == 0
   color = vec4(texture(tex, uv).rgb, 1.0);
#elif CASE == 1
   color = texture(tex, uv);
#elif CASE == 2
   color = vec4(texture(tex, uv).r, 0.25, 0.5, 1.0);
#elif CASE == 3
   color = vec4(texture(tex, uv).rg, 0.5, 1.0);
#elif CASE == 4
   // Both coordinate words are still needed after the texture instruction.
   color = vec4(texture(tex, uv).rg, uv);
#elif CASE == 5
   color = vec4(texture(tex, uv).ga, 0.25, 1.0);
#elif CASE == 6
   color = texture(tex, uv, -0.75);
#elif CASE == 7
   // Keep location 0 live so that the sampled varying has a nonzero offset.
   color = vec4(texture(tex, rotated).rg, uv);
#elif CASE == 8
   // Exercise the other varying alongside a single-use location 0.
   color = vec4(texture(tex, uv).rg, rotated);
#else
#error CASE must be in the range 0 through 8
#endif
}
