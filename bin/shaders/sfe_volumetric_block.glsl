#ifndef SFE_VOLUMETRIC_BLOCK_GLSL
#define SFE_VOLUMETRIC_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the sun's light in the air (volumetric.fs, VolumeLightPass) is given.
// Shared with C++: renderModule/renderPasses/VolumeLightPass.h is its home (renderModule/GpuShared.h).

struct SfeVolumetricBlock {
    vec3 viewPos;
    float density SFE_INIT(0.022f);
    vec3 lightDir SFE_INIT(vec3(0.f, -1.f, 0.f));
    float anisotropy SFE_INIT(0.68f);
    vec3 lightColor SFE_INIT(vec3(1.f, 0.96f, 0.88f));
    float intensity SFE_INIT(2.4f);
    vec2 resolution SFE_INIT(vec2(1.f));
    int cascadeCount SFE_INIT(4);
    float maxDistance SFE_INIT(70.f);
    int firstCascade; // the first that holds every caster towards the sun (CsmFrame::firstWhole): those before it, only what stands near them
    float pad0;
    float pad1;
    float pad2;
};

#endif
