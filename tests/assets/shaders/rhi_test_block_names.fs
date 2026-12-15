#version 450 core
#include "sfe.glsl"

layout(location = 0) out vec4 fragColor;

// A block named as one of the engine's own (SharedMatrices, which a backend once rebound to 5 by its name), declared at
// binding 3. The test binds another buffer at 5: a backend that follows the name reads that one.
layout(SFE_SET(0, 3), std140) uniform SharedMatrices {
    vec4 color;
} block;

void main() {
    fragColor = block.color;
}
