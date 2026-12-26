#version 450
layout(location = 0) flat in uint layer;
layout(location = 0) out vec4 color;
#ifdef BENCH_MRT
layout(location = 1) out vec4 c1;
layout(location = 2) out vec4 c2;
layout(location = 3) out vec4 c3;
layout(location = 4) out vec4 c4;
layout(location = 5) out vec4 c5;

vec4 shade(uvec2 xy, uint target)
{
    return vec4(vec3((xy + target * uvec2(17, 31)) & 255u, layer + 7u * target) / 255.0, 1.0);
}
#endif
void main()
{
    uvec2 xy = uvec2(gl_FragCoord.xy) & 255u;
    color = vec4(vec3(xy, layer) / 255.0, 1.0);
#ifdef BENCH_MRT
    c1 = shade(xy, 1u);
    c2 = shade(xy, 2u);
    c3 = shade(xy, 3u);
    c4 = shade(xy, 4u);
    c5 = shade(xy, 5u);
#endif
}
