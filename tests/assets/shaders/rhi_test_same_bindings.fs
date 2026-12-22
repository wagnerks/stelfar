#version 450 core
#include "sfe.glsl"

layout(location = 0) out vec4 fragColor;

// Two sets with the same binding number: a set and a binding name a descriptor on every backend, so each block
// reads its own set's buffer. std140 for the reason rhi_test_uniform.fs gives.
layout(SFE_SET(0, 0), std140) uniform SameBindingSetZero {
    vec4 color;
} setZero;

layout(SFE_SET(1, 0), std140) uniform SameBindingSetOne {
    vec4 color;
} setOne;

void main() {
    fragColor = vec4(setZero.color.rg, setOne.color.rg);
}
