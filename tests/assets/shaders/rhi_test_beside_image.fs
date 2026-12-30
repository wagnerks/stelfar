#version 450 core
#include "sfe.glsl"

layout(location = 0) out vec4 fragColor;

layout(SFE_SET(0, 0)) uniform sampler2D made;

void main() {
    fragColor = texelFetch(made, ivec2(int(gl_FragCoord.x), 0), 0);
}
