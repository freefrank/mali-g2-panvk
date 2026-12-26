#version 450

// Compile with -S frag for the built-in VS. For FSRUN_VS_SHARED=1 use
// -S vert -DVERT=1 and -S frag -DSHARED=1. With the default zero UBO,
// odd draw totals give red and even totals green. A stale stage disagrees.
layout(set = 0, binding = 0, std140) uniform Params { uint tag; } u;

#ifdef VERT
layout(location = 0) flat out uint vertex_tag;

void main()
{
    vec2 p = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    vertex_tag = u.tag & 1u;
}
#else
#ifdef SHARED
layout(location = 0) flat in uint vertex_tag;
#endif
layout(location = 0) out vec4 color;

void main()
{
    uint tag = u.tag & 1u;
#ifdef SHARED
    color = vec4(1u - vertex_tag, tag, 0.0, 1.0);
#else
    color = vec4(1u - tag, tag, 0.0, 1.0);
#endif
}
#endif
