#version 450

layout(set = 0, binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;

#ifdef SCATTER
#define TEX_SIZE 1024
#else
#define TEX_SIZE 256
#endif

vec4 sampleAt(ivec2 p)
{
#ifdef SCATTER
    p = p * ivec2(157, 433) + p.yx * ivec2(222, 302);
#endif
    p &= ivec2(TEX_SIZE - 1);
#ifdef GATHER
    return textureGather(tex, (vec2(p) + 0.75) / float(TEX_SIZE), 0);
#else
    return texelFetch(tex, p, 0);
#endif
}

void main()
{
    ivec2 p = ivec2(gl_FragCoord.xy);
    vec4 a = sampleAt(p);
    vec4 b = sampleAt(p + ivec2(11, 73));
    vec4 c = sampleAt(p + ivec2(57, 23));
    vec4 d = sampleAt(p + ivec2(37, 131));
    vec4 v = (a + b) + (c + d);
#if defined(DERIVATIVE)
    color = dFdxFine(v) + dFdyFine(v);
#elif defined(IMPLICIT_LOD)
    color = texture(tex, v.xy * 0.25);
#else
    // Only the first lookup feeds the derivatives.
    color = v + dFdxFine(a) + dFdyFine(a);
#endif
}
