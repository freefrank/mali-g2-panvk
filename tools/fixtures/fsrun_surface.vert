#version 450
layout(location=0) in vec4 vars;
layout(location=1) in vec4 params;
layout(location=1) out vec3 uv;
layout(location=2) out vec3 normal;
layout(location=3) out vec3 pos;
#ifdef LEAF
layout(location=4) flat out int id;
layout(location=5) flat out int group_id;
layout(location=6) flat out float weight;
layout(location=7) out vec3 tint;
layout(location=8) flat out uint bloom;
layout(location=9) flat out uint variant;
layout(location=10) flat out float scale;
#else
layout(location=4) out float weight;
layout(location=5) out float scale;
layout(location=7) flat out uint variant;
layout(location=8) out float distance_scale;
#endif
void main()
{
    vec2 q = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(2.0*q - 1.0, 0.4, 1.0);
    uv = vec3(q, 0.6);
    normal = params.xyz;
    pos = vec3(2.0*q - 1.0, 0.4);
    weight = vars.x;
    scale = vars.y;
    variant = uint(params.w);
#ifdef LEAF
    id = int(vars.z);
    group_id = int(vars.w);
    bloom = uint(vars.y);
    tint = vec3(0.6, 0.7, 0.4);
#else
    distance_scale = vars.z * 0.0007;
#endif
}
