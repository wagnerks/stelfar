#ifndef SFE_MEDIA_BLOCK_GLSL
#define SFE_MEDIA_BLOCK_GLSL
#include "sfe_shared.glsl"
#include "sfe_environment.glsl"
#include "sfe_medium.glsl"
// What the media's pass (media.fs) reads: the lights and the media in sight.
// Shared with C++: renderModule/renderPasses/MediaPass.cpp is its home (renderModule/GpuShared.h).

struct SfeMediaBlock {
    SfeLightParams sky;
    vec4 view;  // far plane, the settings' gain on the environment, other lights, media
    vec4 light; // the key light's radiance and the shadow grid's reach (0 if none)
    vec4 otherToLight[kSfeMediaOtherLights];
    vec4 otherRadiance[kSfeMediaOtherLights];
    SfeMedium media[kSfeMedia];
};

#endif
