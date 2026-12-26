#version 450

layout(location = 0) flat out uint layer;

void main()
{
    layer = uint(gl_VertexIndex) / 3u;
    uint vertex = uint(gl_VertexIndex) % 3u;
    vec2 uv = vec2(vertex == 1u ? 2 : 0, vertex == 2u ? 2 : 0);
    // The first triangle covers the whole target. Later layers leave a strip
    // of the previous layer visible at an exact pixel boundary.
    float left = float(layer) * 0.125;
    gl_Position = vec4(mix(vec2(left, 0), vec2(1), uv) * 2.0 - 1.0, 0.0, 1.0);
}
