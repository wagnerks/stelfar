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

    float fogStart;
    float drawDistance; // the far plane
    int pointLightsSize;
    int cascadeCount;

    vec3 ambientColor;
    float ssaoAmount SFE_INIT(1.f);

    vec3 viewDir SFE_INIT(vec3(0.f, 0.f, 1.f));
    float iblStrength SFE_INIT(1.f);
    float shadowAmbient SFE_INIT(0.42f);
    float padLook0; // SSS wrap
    float padLook1; // SSS strength
    float debugTerm;
    float sheenStrength;
    float rimStrength;
    float taaFrame SFE_INIT(-1.f); // -1 without TAA
    float reserved;
    float fillSky; // the sky's light overhead a fill of a shade is given for (MaterialComponent::fillLight), 0 as given
    float ssaoSun; // the share of the AO the sun's light takes
    float volumeCount;
    float volumePadding;
    SfeAmbientVolume volumes[kSfeAmbientVolumes];
    // What stands over the scene (SkyCoverPass): world to its map, and x the share of the sky it takes (0: no map), y
    // the lift (sfe_sky_cover.glsl).
    mat4 skyCoverMatrix SFE_INIT(mat4(1.f));
    vec4 skyCover;
};

#endif
