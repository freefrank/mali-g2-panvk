#version 450
layout(set=0,binding=0) uniform texture2D imageA;
layout(set=0,binding=1) uniform texture2D imageB;
layout(set=0,binding=2) uniform sampler samplers[2];
layout(push_constant) uniform Push { uint slot; } p;
layout(location=0) out vec4 result;
void main() {
    uint i = p.slot & 1u;
    vec2 uv = gl_FragCoord.xy / vec2(64.0);
    vec2 d = vec2(0.03125, 0.0625);
    vec4 a = textureLod(sampler2D(imageA, samplers[i]), uv, 0.0);
    vec4 b = textureLod(sampler2D(imageA, samplers[i]), uv + d.xy, 0.0);
    vec4 c = textureLod(sampler2D(imageB, samplers[i]), uv, 0.0);
    vec4 e = textureLod(sampler2D(imageB, samplers[i]), uv - d.yx, 0.0);
    vec4 f = textureLod(sampler2D(imageA, samplers[i]), uv + d.yx, 0.0);
    result = vec4(a.r + 0.5 * b.r, c.g - 0.25 * e.g, f.b, a.a + c.a);
}
