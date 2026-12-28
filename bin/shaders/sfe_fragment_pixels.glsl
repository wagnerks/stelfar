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

// Which of its pixels a fragment is shaded at, from its middle, in pixels: 0 where it is one pixel; else one of them and,
// in the next fragment that way, the other, by turns (shading_rate.cs reckons with it). All shaded at their middles,
// lines two pixels apart met every fragment at the same place: a plain block, lighter or darker than the one beside it,
// with nothing in it to say it should be shaded finely. By turns each way by itself, not as on a chessboard: that made
// lines a grain alike both ways, which hides what it loses.
vec2 sfeShadedPixel() {
#ifdef SFE_COARSE_SHADING
    return (sfeFragmentPixels() - 1.0) * (vec2((ivec2(gl_FragCoord.xy) >> 1) & 1) - 0.5);
#else
    return vec2(0.0);
#endif
}

// `v`, which comes from the vertices, at that pixel. Its derivatives are taken of `v` itself, never of this.
vec2 sfeAtShadedPixel(vec2 v) {
    vec2 shaded = sfeShadedPixel() / sfeFragmentPixels();
    return v + dFdx(v) * shaded.x + dFdy(v) * shaded.y;
}
vec3 sfeAtShadedPixel(vec3 v) {
    vec2 shaded = sfeShadedPixel() / sfeFragmentPixels();
    return v + dFdx(v) * shaded.x + dFdy(v) * shaded.y;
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
