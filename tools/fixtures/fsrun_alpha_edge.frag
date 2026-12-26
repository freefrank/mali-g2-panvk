#version 450

layout(location = 0) out vec4 color;

void main()
{
    uvec2 p = uvec2(gl_FragCoord.xy);
    float u = (float(p.x) + 0.5) / 255.0;
    float linear = u <= 0.04045 ? u / 12.92 : pow((u + 0.055) / 1.055, 2.4);
    float bias = (float(p.y) - 128.0) * 0.0000001;
    color = vec4(u + bias, linear + bias, 4.0 * u - 1.5, 1);
}
