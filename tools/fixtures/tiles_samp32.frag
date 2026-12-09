#version 450
// Same 32 taps as tiles_fetch32.frag, read with textureLod through the nearest sampler.
layout(binding = 0) uniform sampler2D tex;
layout(location = 0) out vec4 color;
void main() {
   vec2 inv = 1.0 / vec2(textureSize(tex, 0));
   vec4 sum = vec4(0);
   for (int i = 0; i < 32; i++) {
      vec2 o = vec2((i * 7) % 9 - 4, (i * 5) % 9 - 4);
      sum += textureLod(tex, (gl_FragCoord.xy + o) * inv, 0.0);
   }
   color = sum * (1.0 / 32.0);
}
