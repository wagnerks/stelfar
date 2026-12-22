#ifndef SFE_VOLUMETRIC_BLOCK_GLSL
#define SFE_VOLUMETRIC_BLOCK_GLSL
#include "sfe_shared.glsl"
#include "sfe_medium.glsl"
// What the sun's light in the air (volumetric.fs, VolumeLightPass) is given.
// Shared with C++: renderModule/renderPasses/VolumeLightPass.h is its home (renderModule/GpuShared.h).

struct SfeVolumetricBlock {
    vec3 viewPos;
    float density SFE_INIT(1.f);    // how many times as thick the air is to this light as its media are
    vec3 lightDir SFE_INIT(vec3(0.f, -1.f, 0.f));
    float anisotropy SFE_INIT(0.68f);
    float intensity SFE_INIT(1.f);
    float maxDistance SFE_INIT(70.f);
    int cascadeCount SFE_INIT(4);
    int firstCascade; // the first that holds every caster towards the sun (CsmFrame::firstWhole): those before it, only what stands near them
    int mediaCount;
    float pad0;
    float pad1;
    float pad2;
    SfeMedium media[kSfeMedia];     // the scene's (Render::Media), the first mediaCount of them
};

#endif
