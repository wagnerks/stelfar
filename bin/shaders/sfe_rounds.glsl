#ifndef SFE_ROUNDS_GLSL
#define SFE_ROUNDS_GLSL
// A material drawn in rounds (renderModule/MaterialRounds.h): which pixels a round leaves to the next, a word a pixel, a
// plane of them a round but the last (binding 39 of set 0, GeometryPass's, cleared before the first round of a frame).
// A word, not a bit: a pixel writes its own, plainly, where 32 pixels sharing a word needed an atomic, which Direct3D 11's
// compiler takes nowhere gradients follow (X3662), so the ground could not be drawn in rounds there.
// A round that leaves a pixel calls sfeRoundLeave and discards it; before the next round GeometryPass puts the pixels
// left it in the stencil (rounds_left.fs asks sfeRoundLeftHere), and the round is drawn on those alone. So each pixel is
// shaded by the first round that keeps it, by no other, and no round writes the depth or the stencil. Each declares
// layout(early_fragment_tests) in;, so it is run on no pixel what was drawn over the depth hides: without it a shader
// that writes here has to be run on each pixel before its tests, as its writes count either way. A pixel shaded a block
// at once (SFE_COARSE_SHADING) leaves the block's bit, the one under its middle, and is found there at the same rate.
// Included after the SharedMatrices block, named `matrices`, whose picture's size it reads. Empty unless SFE_ROUND is
// defined, so a material's shader includes it in every variant at its top level: ShaderBase pastes a file once a
// shader, at its first #include, blind to the preprocessor.
#ifdef SFE_ROUND

layout(SFE_SET(0, 39), std430) buffer SfeRoundsLeft {
    uint sfeRoundsLeft[];
};

// The pixel's word in the plane of what round `round` leaves: a plane is the picture's pixels row by row.
uint sfeRoundsWord(int round) {
    uvec2 size = uvec2(matrices.screen.xy);
    uvec2 at = min(uvec2(gl_FragCoord.xy), size - 1u);
    return uint(round) * (size.x * size.y) + at.y * size.x + at.x;
}

// This pixel left to the next round: then discard it.
void sfeRoundLeave() {
    sfeRoundsLeft[sfeRoundsWord(SFE_ROUND)] = 1u;
}

// Whether the round before left this pixel to this one; never in the first.
bool sfeRoundLeftHere() {
    return sfeRoundsLeft[sfeRoundsWord(SFE_ROUND - 1)] != 0u;
}
#endif
#endif
