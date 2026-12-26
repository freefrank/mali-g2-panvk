#version 450
layout(location = 0) flat in uint layer;
layout(location = 0) out vec4 color;
void main()
{
    uvec2 xy = uvec2(gl_FragCoord.xy) & 255u;
    color = vec4(vec3(xy, layer) / 255.0, 1.0);
}
