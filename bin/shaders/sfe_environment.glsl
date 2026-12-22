#ifndef SFE_ENVIRONMENT_GLSL
#define SFE_ENVIRONMENT_GLSL
#include "sfe_shared.glsl"
// Shared with C++: renderModule/SceneLights.h is its home (renderModule/GpuShared.h).

// What a shader reads of the lights and the environment for one light alone: docs/primitives.md.
struct SfeLightParams {
    mat4 invViewProj; // the inverse of the projection by the camera's turn alone: a direction from the eye
    vec4 toKey SFE_INIT(vec4(0.f, 1.f, 0.f, 0.f)); // xyz towards the key light (the brightest directional), w 1 if there is one
    vec4 keyRadiance; // rgb its radiance, w the animation clock, seconds, wrapped as the wind's
    vec4 eye;         // xyz the camera, w 1 if there is an environment
    vec4 ambient;     // rgb the environment's mean radiance over the upper half
};

// The environment's pass (environment.fs): the lights, and x the settings' gain on the environment.
struct SfeEnvironmentBlock {
    SfeLightParams sky;
    vec4 gain;
};

#ifndef SFE_SHARED_TYPES
// The environment's map (Render::Environment): the radiance over the whole sphere of directions, folded octahedrally --
// a direction by its components over the sum of their sizes, the lower half folded out to the corners.
vec2 sfeEnvironmentUv(vec3 dir) {
    dir /= max(abs(dir.x) + abs(dir.y) + abs(dir.z), 1e-8);
    vec2 p = dir.xz;
    if (dir.y < 0.0) {
        p = (1.0 - abs(p.yx)) * vec2(p.x < 0.0 ? -1.0 : 1.0, p.y < 0.0 ? -1.0 : 1.0);
    }
    return p * 0.5 + 0.5;
}

vec3 sfeEnvironment(sampler2D environment, vec3 dir) {
    return textureLod(environment, sfeEnvironmentUv(dir), 0.0).rgb;
}
#endif
#endif
