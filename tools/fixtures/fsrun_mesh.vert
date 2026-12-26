#version 450
layout(location=0) in vec2 p;
void main()
{
    gl_Position = vec4(p.x + float(gl_InstanceIndex), p.y, 0.5, 1.0);
}
