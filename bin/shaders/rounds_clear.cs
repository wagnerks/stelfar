#version 450 core
#include "sfe.glsl"
// The words the rounds of a material drawn in rounds leave each other (sfe_rounds.glsl), cleared before the first round
// of a frame (GeometryPass::shadeGround): the words of the planes the frame's rounds use, nought.
layout(local_size_x = 256) in;

layout(SFE_SET(0, 0), std430) writeonly buffer SfeRoundsLeft { uint words[]; };

// Mirrors GeometryPass::shadeGround's.
SFE_PUSH_BLOCK RoundsClear {
    uint count;
} clear;

void main() {
    const uint i = gl_GlobalInvocationID.x;
    if (i < clear.count) {
        words[i] = 0u;
    }
}
