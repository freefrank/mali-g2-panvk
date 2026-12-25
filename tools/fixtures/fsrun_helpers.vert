#version 450

// Two triangles per square. A 256 x 128 grid needs 196608 vertices.
void main()
{
    const vec2 corners[6] = vec2[6](
        vec2(0, 0), vec2(1, 0), vec2(0, 1),
        vec2(1, 0), vec2(1, 1), vec2(0, 1));
    int cell = gl_VertexIndex / 6;
    vec2 p = vec2(cell % 256, cell / 256) + corners[gl_VertexIndex % 6];
    gl_Position = vec4(p / vec2(128, 64) - 1.0, 0.0, 1.0);
}
