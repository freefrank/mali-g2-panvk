// Draw 6 * GRID_X * GRID_Y * layers vertices as a triangle list.
#if GRID_X < 1 || GRID_Y < 1
#error GRID_X and GRID_Y must be positive
#endif
vec3 gridPosition(out vec2 local, out uint layer)
{
    uint cell = uint(gl_VertexIndex) / 6u;
    layer = cell / (GRID_X * GRID_Y);
    uvec2 ij = uvec2(cell % GRID_X, (cell / GRID_X) % GRID_Y);
    uint v = uint(gl_VertexIndex) % 6u;
    local = vec2(v == 1u || v == 3u || v == 5u, v == 2u || v == 4u || v == 5u);
    vec2 xy = (vec2(ij) + local) / vec2(GRID_X, GRID_Y);
    float z = (float(layer) + 1.0) / 16.0;
#ifdef BACK_TO_FRONT
    z = 1.0 - z;
#endif
    return vec3(2.0 * xy - 1.0, z);
}
