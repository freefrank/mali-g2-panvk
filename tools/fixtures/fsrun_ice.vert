#version 450
layout(location=1) out vec3 point;
void main() {
    vec2 uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    point = vec3(uv.x * 5.0 - 1.0, 0.25, uv.y * 3.0 + 0.5);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.42, 1.0);
}
