#version 450
layout(location=0) in vec4 patch_rect;
layout(location=0) out vec3 normal;
layout(location=1) out vec3 position;

void main()
{
    vec2 q = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    vec2 xz = patch_rect.xy + q * patch_rect.zw;
    gl_Position = vec4(2.0 * q - 1.0, 0.4, 1.0);
    normal = vec3(q.x - 0.5, 0.8 + q.x * 0.05, q.y - 0.5);
    position = vec3(xz.x, 0.1, xz.y);
}
