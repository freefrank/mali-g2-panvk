#version 450

// A fragment shader that discards on a per-pixel condition and one colour output. For
// vulkan_fsrun: the vendor driver's code for it shows whether ATEST is kept when the shader
// can change its coverage.
layout(location = 0) out vec4 color;

void main()
{
   vec2 p = gl_FragCoord.xy;
   float v = fract(p.x * 0.37 + p.y * 0.11);
   if (v < 0.25)
      discard;
   color = vec4(v, p.x * 0.001, p.y * 0.001, 1.0);
}
