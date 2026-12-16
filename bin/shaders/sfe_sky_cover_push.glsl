#ifndef SFE_SKY_COVER_PUSH_GLSL
#define SFE_SKY_COVER_PUSH_GLSL
#include "sfe_shared.glsl"
// What the sky cover's screen passes are pushed (SkyCoverPass, SkyCoverRaysPass): the eye's (sky_cover_eye.fs), and the
// map's rays, marks and own walk (sky_cover_rays.fs, sky_cover_mark.fs, sky_cover_walk.fs).
// Shared with C++: renderModule/renderPasses/SkyCoverPass.cpp and SkyCoverRaysPass.cpp are its homes (renderModule/GpuShared.h).

// The eye's: how much of the sky is left over it.
struct SfeSkyCoverEye {
    mat4 matrix SFE_INIT(mat4(1.f)); // world to the map
    vec4 eye;    // xyz where the eye is, w the lift
    vec4 cover;  // x the share of the sky what stands over a point takes, y the stops the eye does not make up of the dark,
                 // z the share the enclosures round the eye leave (AmbientVolumes::transmission)
};

// The map's: world to it, and its lift.
struct SfeSkyCoverMap {
    mat4 matrix SFE_INIT(mat4(1.f)); // world to the map
    vec4 cover;  // x the lift
};

#endif
