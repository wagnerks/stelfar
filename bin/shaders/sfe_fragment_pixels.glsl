// Included by a fragment shader, after its SFE_COARSE_SHADING where it has it: defined before its first include, as what
// the others share includes this too (sfe_material.glsl, sfe_decals.glsl).
#ifndef SFE_FRAGMENT_PIXELS_GLSL
#define SFE_FRAGMENT_PIXELS_GLSL

// How many of the render's pixels a fragment is wide and high: more than one where its block is shaded coarsely
// (SFE_COARSE_SHADING). A map is read as finely as one pixel would read it even there, its derivatives over these: read
// by the fragment's own size, a level or two coarser, the print and the scratches were gone from the picture the next
// frame's rate is judged by (shading_rate.cs), and the block stayed coarse and blurred for good.
vec2 sfeFragmentPixels() {
#ifdef SFE_COARSE_SHADING
    return max(abs(vec2(dFdx(gl_FragCoord.x), dFdy(gl_FragCoord.y))), vec2(1.0));
#else
    return vec2(1.0);
#endif
}

// How much `v` changes over one pixel of the render, across and down together: fwidth of it, but the same where the block
// is shaded coarsely as where it is not. What is faded out or left out by how much a pixel spans goes by this: by fwidth
// it was gone a step nearer the eye in the coarse blocks, and they stood out of the picture as squares.
float sfePixelWidth(float v) {
    vec2 pixels = sfeFragmentPixels();
    return abs(dFdx(v)) / pixels.x + abs(dFdy(v)) / pixels.y;
}
vec2 sfePixelWidth(vec2 v) {
    vec2 pixels = sfeFragmentPixels();
    return abs(dFdx(v)) / pixels.x + abs(dFdy(v)) / pixels.y;
}

#endif
