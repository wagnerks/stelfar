#ifndef SFE_POINT_LIGHT_GLSL
#define SFE_POINT_LIGHT_GLSL
#include "sfe_shared.glsl"
// The lights beside the sun, as every pass that lights by them has them (Render::sceneLights): the point lights and
// spots in view, nearest first, then the directional lights past the key one. Read by the deferred shading
// (deferred_shading.fs) and by what is lit over the picture (particle_sprite.vs).
// Shared with C++: renderModule/SceneLights.h is its home (renderModule/GpuShared.h).

// A light beside the sun: a point light, a spot, or a directional light past the key one.
const int kSfePointLights = 12;
struct SfePointLight {
    vec3 Position;
    float size;     // metres, the radius of the ball it shines from: how wide what it draws on a mirror is; 0 a point
    vec2 texelSize;
    float bias;
    int samples;
    float radius;
    int offset;     // its first face among all the point lights' shadow layers and matrices
    float pad1;
    float pad2;
    vec3 Color;
    float Linear;
    float Quadratic;
    int Type;       // 0 a point light, 1 a spot, 2 a directional light past the key one
    int Layers;     // its shadow's faces from `offset`: 6 a point light's, 1 a spot's, 0 for none
    float cosInner SFE_INIT(1.f); // a spot's cone along Direction: lit fully inside cosInner, none outside cosOuter
    vec3 Direction;
    float cosOuter;
};

#ifndef SFE_SHARED_TYPES
// How much of a point light's or a spot's Color reaches `at`, in no shadow: dying away before its radius rather than
// ending there in a ring, and a spot's only inside its cone, fading out over the cone's edge; `toLight` the way to it.
// Nought out of its reach, and for a directional light (Type 2), which reaches everywhere along -Direction.
float sfePointLightReach(SfePointLight light, vec3 at, out vec3 toLight) {
    vec3 way = light.Position - at;
    float distance = length(way);
    toLight = way / max(distance, 1e-6);
    float k = distance / light.radius;
    if (light.Type == 2 || k >= 1.0) {
        return 0.0;
    }
    float cone = light.Type == 1 ? smoothstep(light.cosOuter, light.cosInner, dot(-toLight, light.Direction)) : 1.0;
    float window = 1.0 - k * k * k * k;
    window *= window;
    return cone * window / (1.0 + light.Linear * distance + light.Quadratic * distance * distance);
}
#endif

#endif
