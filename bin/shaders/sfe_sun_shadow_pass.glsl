#ifndef SFE_SUN_SHADOW_PASS_GLSL
#define SFE_SUN_SHADOW_PASS_GLSL
#include "sfe_shared.glsl"
// What the sun's shadow mask (sun_shadow.fs, SunShadowPass) is given besides the cascades.
// Shared with C++: renderModule/renderPasses/SunShadowPass.h is its home (renderModule/GpuShared.h).

struct SfeSunShadowPass {
    float tolerance;        // the blur's (block_blur.cs, given it by SunShadowPass)
    float contactLength;    // metres the contact shadow looks toward the sun
    float contactThickness; // metres what it meets is taken to be thick behind what is drawn of it
    float leastTexels;      // the cascades' filter's least radius, texels
    float thinThrough;      // metres of thin sheets over which the sun dies among them, 0 each shadowed or not
    float pad0;
    float pad1;
    float pad2;
};

#endif
