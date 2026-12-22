#ifndef SFE_PARTICLE_LIGHT_GLSL
#define SFE_PARTICLE_LIGHT_GLSL
#include "sfe_shared.glsl"
#include "sfe_environment.glsl"
#include "sfe_particle.glsl"
#include "sfe_point_light.glsl"
// What the particles that are lit read of the light: the specks' -- the motes, the sparks and the fields round the
// camera (particle_sprite.vs) -- and the liquid's surface (particle_liquid_surface.fs).
// Shared with C++: renderModule/renderPasses/ParticlePass.cpp is its home (renderModule/GpuShared.h).

struct SfeSpriteBlock {
    SfeLightParams sky;
    vec4 view; // xy the render size, z shadow cascades, w the sun's intensity setting
    vec4 sunFrom; // x the first cascade the sun is looked up in (sfeSunVisible)
    uvec4 counts; // x the fields, y the lights beside the key one, z the first instance past the particles', w nought
    SfePointLight lights[kSfePointLights]; // Render::sceneLights
    SfeField fields[kSfeFields];           // Particles::fields
};

struct SfeLiquidBlock {
    SfeLightParams sky;
    vec4 view; // z shadow cascades, w the light the scene takes from its irradiance (iblStrength)
    vec4 shade; // as the scene is lit: x how much of the AO it takes, y how far out of the sun a side turned away from
                // it is, z what of the sky's light reaches into a shadow
    vec4 sunFrom; // x the first cascade the sun is looked up in (sfeSunVisible)
};

#endif
