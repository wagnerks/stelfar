#ifndef SFE_DEFERRED_BLOCK_GLSL
#define SFE_DEFERRED_BLOCK_GLSL
#include "sfe_shared.glsl"
#include "sfe_ambient_volume.glsl"
#include "sfe_point_light.glsl"
// What the deferred shading (deferred_shading.fs, LightingPass) reads besides its maps: its numbers (the lights beside
// the sun are sfe_point_light.glsl's).
// Shared with C++: renderModule/renderPasses/LightingPass.h is its home (renderModule/GpuShared.h).

// The pass's numbers (its PushConstants block).
struct SfeDeferredBlock {
    vec3 viewPos;
    float shadowIntensity SFE_INIT(1.f);

    int pointLightsSize;
    int cascadeCount;
    float ssaoAmount SFE_INIT(1.f);
    float ssaoSun; // the share of the AO the sun's light takes

    float iblStrength SFE_INIT(1.f);
    float shadowAmbient SFE_INIT(1.f);
    float fillSky; // the sky's light overhead a fill of a shade is given for (MaterialComponent::fillLight), 0 as given
    float debugTerm;

    float sssWrap; // how far a light goes round what scatters it under itself
    float sssStrength;
    float sheenStrength;
    float rimStrength;

    float taaFrame SFE_INIT(-1.f); // -1 without TAA
    float volumeCount;
    float sssThrough; // how much of a light behind a body that scatters it under itself comes through where it is thin
    float reserved1;
    SfeAmbientVolume volumes[kSfeAmbientVolumes];
    // What stands over the scene (SkyCoverPass): world to its map, and x the share of the sky it takes (0: no map), y
    // the lift (sfe_sky_cover.glsl).
    mat4 skyCoverMatrix SFE_INIT(mat4(1.f));
    vec4 skyCover;
};

#endif
