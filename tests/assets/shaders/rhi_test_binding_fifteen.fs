#version 450 core
#include "sfe.glsl"

layout(location = 0) out vec4 fragColor;

// A descriptor at binding 15 beside the push constants: the push block takes no binding of any set's.
layout(SFE_SET(0, 15), std140) uniform FifteenBlock {
    vec4 color;
} fifteen;

SFE_PUSH_BLOCK FifteenPush {
    vec4 color;
} pc;

void main() {
    fragColor = vec4(fifteen.color.rg, pc.color.rg);
}
