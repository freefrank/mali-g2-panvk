#version 450
struct Entry {
   vec4 prefix;
   mat4x3 value;
};
layout(set = 0, binding = 0, std140) uniform Data { Entry entries[3]; } src;
layout(set = 0, binding = 1, std140) uniform Params { uint index; } params;
layout(location = 0) out vec4 color;

void main()
{
   uint i = params.index;
   vec3 sum = src.entries[i].value[0] + 2.0 * src.entries[i].value[1]
            + 4.0 * src.entries[i].value[2] + 8.0 * src.entries[i].value[3];
   color = vec4(sum, float(i + 1u));
}
