// Included by a fragment shader after FragPos, TBN and vRest are declared (and after its SFE_COARSE_SHADING where it has it).
#ifndef SFE_SURFACE_STEPS_GLSL
#define SFE_SURFACE_STEPS_GLSL
#include "sfe_fragment_pixels.glsl"

// How far the surface goes from this pixel to the next one right (X) and up (Y): its place, metres in the world; its place
// at rest (vRest); and how much its smooth normal (TBN[2], as it comes, not of unit length) turns. Taken once, first thing
// in main (sfeTakeSteps), and read from here ever after. A derivative taken where it is needed is one taken inside a
// branch: where the pixel beside goes another way (a relief fading out, a clod ending) it is anything at all, and along
// that line the surface came out in bright dots.
// A pixel of the render even where a block of them is shaded as one (sfeFragmentPixels): told by the block, a relief too
// fine for it was gone there, and the block beside it, shaded pixel by pixel, showed it: squares of grain on a smooth thing.
vec3 sfePlaceX;
vec3 sfePlaceY;
vec3 sfeRestX;
vec3 sfeRestY;
vec3 sfeTurnX;
vec3 sfeTurnY;

// `placeX` and `placeY` how FragPos goes over the fragment: dFdx and dFdy of it, or closer (sfeWayFromEye).
void sfeTakeSteps(vec3 placeX, vec3 placeY) {
    vec2 each = 1.0 / sfeFragmentPixels();
    sfePlaceX = placeX * each.x;
    sfePlaceY = placeY * each.y;
    sfeRestX = dFdx(vRest) * each.x;
    sfeRestY = dFdy(vRest) * each.y;
    sfeTurnX = dFdx(TBN[2]) * each.x;
    sfeTurnY = dFdy(TBN[2]) * each.y;
}
#endif
