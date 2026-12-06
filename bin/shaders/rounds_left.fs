#version 450 core
#include "sfe.glsl"
// The pixels round SFE_ROUND - 1 of a material drawn in rounds left to round SFE_ROUND (sfe_rounds.glsl's words), marked
// in the stencil over the whole picture before that round is drawn (Render::Rounds::leftState, GeometryPass::
// shadeGround): so the round, a costly program, runs on them alone, the rest rejected by the stencil before they are
// shaded. Shaded a block at once where the rounds are, by the same rate image: its word is the block's.
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
// Always made with its round (Rounds::leftShader); the second round's when compiled plain.
#ifndef SFE_ROUND
#define SFE_ROUND 1
#endif
#include "sfe_rounds.glsl"

void main() {
    if (!sfeRoundLeftHere()) {
        discard;
    }
}
