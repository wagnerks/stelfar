#version 450 core
#include "sfe.glsl"

// Unsigned integers into an RGBA32UI target, a byte each in its own place: 0x11, 0x22 << 8, 0x33 << 16, 0x44 << 24.
layout(location = 0) out uvec4 fragValue;

void main() {
    fragValue = uvec4(0x11u, 0x2200u, 0x330000u, 0x44000000u);
}
