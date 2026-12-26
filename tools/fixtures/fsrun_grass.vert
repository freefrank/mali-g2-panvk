#version 450
#ifdef GRID_X
#extension GL_GOOGLE_include_directive : require
#include "fsrun_grid.glsl"
#endif
layout(location=0) in vec4 blade;
layout(location=1) in vec4 tint;
layout(location=0) out vec3 albedo;
layout(location=2) out vec3 normal;
layout(location=3) out vec3 position;
layout(location=5) out vec3 face;
layout(location=7) out vec2 uv;
layout(location=8) out float scale;
layout(location=9) out vec3 edge;

void main()
{
#ifdef GRID_X
    vec2 q;
    uint layer;
    gl_Position = vec4(gridPosition(q, layer), 1.0);
#else
    vec2 q = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(2.0 * q - 1.0, 0.4, 1.0);
#endif
    vec2 p = 2.0 * q - 1.0;
    albedo = tint.rgb * vec3(0.5 + q.x, 0.6 + q.y, 1.1 - 0.5 * q.x);
    normal = vec3(p.x, tint.a, p.y);
    position = vec3(p, -blade.w);
    face = vec3(p.y, 0.4 + p.x, p.y - 0.25 * p.x);
    uv = vec2(q.x, blade.x);
    scale = blade.y;
    edge = vec3(q.y * blade.z, q.x, blade.z);
}
