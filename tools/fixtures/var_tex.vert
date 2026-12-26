#version 450

layout(location = 0) out vec2 uv;
layout(location = 1) out vec2 rotated;

void main()
{
   vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
   // Keep the triangle full screen while varying the perspective divisor.
   float w = 1.0 + dot(p, vec2(0.25, 0.5));
   gl_Position = vec4((p * 2.0 - 1.0) * w, 0.0, w);
   uv = p;
   rotated = vec2(1.0 - p.y, p.x);
}
