// Included by a fragment shader, after its SFE_COARSE_SHADING where it has it.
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

#endif
