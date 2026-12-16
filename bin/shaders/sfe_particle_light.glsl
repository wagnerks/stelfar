#ifndef SFE_PARTICLE_LIGHT_GLSL
#define SFE_PARTICLE_LIGHT_GLSL
#include "sfe_shared.glsl"
#include "sfe_environment.glsl"
// What the particles that are lit read of the light: the motes' and sparks' (particle_sprite.vs) and the liquid's
// surface (particle_liquid_surface.fs).
// Shared with C++: renderModule/renderPasses/ParticlePass.cpp is its home (renderModule/GpuShared.h).

struct SfeSpriteBlock {
    SfeLightParams sky;
    vec4 view; // xy the render size, z shadow cascades, w the sun's intensity setting
    vec4 sunFrom; // x the first cascade the sun is looked up in (sfeSunVisible)
};

struct SfeLiquidBlock {
    SfeLightParams sky;
    vec4 view; // z shadow cascades, w the light the scene takes from its irradiance (iblStrength)
    vec4 shade; // as the scene is lit: x how much of the AO it takes, y how far out of the sun a side turned away from
                // it is, z what of the sky's light reaches into a shadow
    vec4 sunFrom; // x the first cascade the sun is looked up in (sfeSunVisible)
};

#endif
