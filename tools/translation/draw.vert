#version 450
layout(location = 0) flat out uint layer;
void main()
{
    uint id = uint(gl_VertexIndex);
#ifdef BENCH_GRID
    uint cell = id / 6u;
    uint v = id % 6u;
    uvec2 xy = uvec2(cell % 64u, (cell / 64u) % 36u);
    xy += uvec2(v == 1u || v == 3u || v == 5u, v == 2u || v == 4u || v == 5u);
    gl_Position = vec4(vec2(xy) / vec2(32, 18) - 1.0, 0.5, 1);
    layer = 1u + cell / (64u * 36u);
#else
    uint i = id % 3u;
    gl_Position = vec4(i == 1u ? 3 : -1, i == 2u ? 3 : -1, 0.5, 1);
    layer = 1u + id / 3u;
#endif
}
