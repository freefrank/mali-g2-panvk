#version 450
layout(location = 0) flat out uint layer;
void main()
{
    uint id = uint(gl_VertexIndex);
    uint i = id % 3u;
    gl_Position = vec4(i == 1u ? 3 : -1, i == 2u ? 3 : -1, 0.5, 1);
    layer = 1u + id / 3u;
}
