#ifndef SFE_POST_GLSL
#define SFE_POST_GLSL
// The block the post shaders share, std140.
// Shared with C++: renderModule/renderPasses/FinalPass.h is its home (renderModule/GpuShared.h).
#include "sfe_shared.glsl"

const int kSfeSeenLights = 4;

struct SfePostBlock {
    float bloomStrength SFE_INIT(0.62f);
    float exposure SFE_INIT(0.92f);
    float keyHeight SFE_INIT(1.f);      // how high the key light stands, 1 overhead, 0 level, 1 without one: for the application's grade (sfe_user_grade.glsl)
    float ca SFE_INIT(0.0028f);
    // How hard the sharpening pulls. 0 leaves the image as TAA resolved it; 1 is as far as the filter
    // goes without ringing.
    float sharpness SFE_INIT(0.5f);
    float autoExposure SFE_INIT(1.f);   // 1 to follow the scene's brightness
    float flareStrength;
    float warmth;         // -1 cool .. 1 warm
    float saturation SFE_INIT(1.f);
    float contrast SFE_INIT(1.f);
    float sunU;           // where the sun is on screen, UV
    float sunV;
    float sunInFront;     // 1 when the sun is in front of the camera
    float aspect SFE_INIT(1.f);         // width over height
    float adaptSeconds;   // since the last frame; very large to adapt at once
    float adaptSpeed SFE_INIT(1.f);     // how fast the eye follows more light, per second
    vec4 sunColor;        // rgb radiance of the sun, 0 without an outdoor sky
    vec4 extra;           // x how strong the sun's rays are, yz how far the picture reaches aside and up a metre ahead of the eye, w the frame's number for the glare (bloom_extract.fs)
    vec4 glow;            // the wide glow: x how strong, y how far it spreads, z from how many times white, w unused
    // The lights that shine into the eye (Render::SeenLights): x the luminance it adapts to over the picture's own, y how fast it follows
    // less light, per second, z how bright each is spread at its source, 0 none, w one over the square of the radians half of it is left at.
    vec4 seen;
    vec4 pupil;           // x what the pupil lets in over what it would once used to the light, 1 used to it, y the share of its bright places' brightness it is used to at the least, zw unused
    vec4 seenWay[kSfeSeenLights];   // xyz the way to each from the eye, the view's
    vec4 seenLight[kSfeSeenLights]; // rgb what of it falls on the eye, 0 none
};

#ifndef SFE_SHARED_TYPES
layout(SFE_SET(0, 15), std140) uniform PostBlock {
    SfePostBlock params;
};
#endif

#endif
