#version 450 core
#include "sfe.glsl"

layout(location = 0) out vec4 fragColor;

// One set of two blocks, bound after a pipeline of two sets (RhiRulesTests): each block reads this set's buffer, the
// other pipeline's set 1 is no set of this one. std140 for the reason rhi_test_uniform.fs gives.
layout(SFE_SET(0, 0), std140) uniform OneSetFirst {
    vec4 color;
} first;

layout(SFE_SET(0, 1), std140) uniform OneSetSecond {
    vec4 color;
} second;

void main() {
    fragColor = vec4(first.color.rg, second.color.rg);
}
