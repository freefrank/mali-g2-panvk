#version 450

// 128 x 64 quads, six vertices each. Pair with tx_grid.frag and FSRUN_VS_SHARED=1.
#ifndef CASE
#define CASE 0
#endif

layout(binding = 0) uniform sampler2D t0;
layout(binding = 1) uniform sampler2D t1;
layout(binding = 2) uniform sampler2D t2;
layout(binding = 3) uniform sampler2D t3;
layout(location = 0) out vec4 channels;

void main()
{
   int cell = gl_VertexIndex / 6;
   int corner = gl_VertexIndex % 6;
   ivec2 p = ivec2(cell & 127, cell >> 7);
   p.x += int(corner == 1 || corner == 4 || corner == 5);
   p.y += int(corner == 2 || corner == 3 || corner == 5);
   vec2 xy = vec2(p) * vec2(1.0 / 128.0, 1.0 / 64.0);
   vec2 uv = xy * 0.875 + 0.0625;
   float a = textureLod(t0, uv, 0.0).b;
   float c = textureLod(t2, uv.yx, 0.0).r;
#if CASE == 0 || CASE == 1
   float b = textureLod(t1, uv, 0.0).r;
   float d = textureLod(t3, uv.yx, 0.0).a;
#elif CASE == 2
   float b = textureLod(t1, uv * 0.5, 0.0).r;
   float d = textureLod(t3, uv.yx * 0.5, 0.0).a;
#elif CASE == 3
   float b = textureLodOffset(t1, uv, 0.0, ivec2(1, 0)).r;
   float d = textureLod(t3, uv.yx, 1.0).a;
#else
#error CASE must be 0 through 3
#endif
   channels = vec4(a, b, c, d);
   gl_Position = vec4(xy * 2.0 - 1.0, 0.5, 1.0);
#if CASE != 1
   gl_Position.z = dot(channels, vec4(0.125)) + 0.25;
#endif
}
