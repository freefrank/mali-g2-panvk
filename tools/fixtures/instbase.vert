#version 450
/* Regression case for an indirect draw followed by a direct draw with the same state
 * (vulkan_draw mode "instbase"). The push constant and gl_InstanceIndex come from the vertex
 * FAU block, the per-instance attribute from the vertex resource table. */
layout(push_constant) uniform Push { uint magic; } push;
layout(location = 0) in uint per_instance;
layout(location = 0) flat out uint instance;
void main() {
    float x = float((gl_VertexIndex << 1) & 2);
    float y = float(gl_VertexIndex & 2);
    gl_Position = vec4(x * 2.0 - 1.0, y * 2.0 - 1.0, 0.0, 1.0);
    bool ok = push.magic == 0x600d1234u && per_instance == 100u + uint(gl_InstanceIndex);
    instance = ok ? uint(gl_InstanceIndex) : 0xffffffffu;
}
