#version 450

layout(location=0) out vec4 a;
layout(location=1) noperspective out vec4 b;
layout(location=2) out vec4 c;
layout(location=3) noperspective out vec4 d;

void main()
{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    float w = 1.0 + p.x * 0.5 + p.y * 1.5;
    gl_Position = vec4((2.0 * p - 1.0) * w, 0.25, w);
    a = vec4(p, p.x + p.y, p.x - p.y);
    b = vec4(1.0 - p, p.y, p.x);
    c = vec4(p.y, p.x, 1.0 - p);
    d = vec4(p.x + p.y, p.x, p.y, p.y - p.x);
}
