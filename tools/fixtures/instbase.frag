#version 450
layout(location = 0) flat in uint instance;
layout(location = 0) out vec4 color;
void main() {
    /* The indirect draws (firstInstance 5) fill the left half red, the direct draw
     * (firstInstance 0) the right half green. Anything else is blue everywhere. */
    if (instance == 5u) {
        if (gl_FragCoord.x >= 8.0)
            discard;
        color = vec4(1.0, 0.0, 0.0, 1.0);
    } else if (instance == 0u) {
        if (gl_FragCoord.x < 8.0)
            discard;
        color = vec4(0.0, 1.0, 0.0, 1.0);
    } else {
        color = vec4(0.0, 0.0, 1.0, 1.0);
    }
}
