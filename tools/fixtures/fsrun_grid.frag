#version 450
#if TARGETS != 1 && TARGETS != 3 && TARGETS != 6 && TARGETS != 8
#error TARGETS must be 1, 3, 6 or 8
#endif
layout(location = 0) in vec2 uv;
layout(location = 1) flat in uint layer;
layout(location = 0) out vec4 color0;
#if TARGETS > 1
layout(location = 1) out vec4 color1;
layout(location = 2) out vec4 color2;
#endif
#if TARGETS > 3
layout(location = 3) out vec4 color3;
layout(location = 4) out vec4 color4;
layout(location = 5) out vec4 color5;
#endif
#if TARGETS > 6
layout(location = 6) out vec4 color6;
layout(location = 7) out vec4 color7;
#endif

vec4 shade(uint k)
{
    uvec2 p = uvec2(gl_FragCoord.xy);
    uint i = (p.x ^ p.y) + 5u * layer;
    uvec3 bits = (uvec3(p, i) + k * uvec3(3, 5, 7)) & 15u;
    return vec4(vec3(bits) / 16.0, 0.5);
}

void main()
{
#ifdef CUTOUT
    if (uv.x < (layer % 2u == 0u ? 0.5 : 0.25))
        discard;
#endif
    color0 = shade(0u);
#if TARGETS > 1
    color1 = shade(1u);
    color2 = shade(2u);
#endif
#if TARGETS > 3
    color3 = shade(3u);
    color4 = shade(4u);
    color5 = shade(5u);
#endif
#if TARGETS > 6
    color6 = shade(6u);
    color7 = shade(7u);
#endif
}
