#version 450 core
#include "sfe.glsl"
#include "sfe_media_block.glsl"
#include "sfe_environment.glsl"
#include "sfe_medium.glsl"
#include "sfe_volume_light.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor; // rgb the light added, a what is left of the image behind
layout(SFE_SET(0, 7)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 20)) uniform sampler2D environment;
layout(SFE_SET(0, 15), std140) uniform MediaBlock {
    SfeMediaBlock fog;
};
const float PI = 3.14159265;
// Metres a ray that shows the background is looked along.
const float kBackgroundDistance = 4000.0;
#include "sfe_user_medium.glsl"

// The light a medium of anisotropy `g` scatters towards the eye along `dir`, per unit of its scattering: the environment
// as its phase weighs it and every directional light by its phase, unshadowed (the shafts of the key light through what casts
// its shadow are the volume light's grid's, laid over: sfeVolumeLight).
vec3 sfeMediumLight(vec3 dir, float g) {
    // The environment from all round, weighed by the phase: a medium scattering forwards (g towards 1) shows mostly the
    // light from behind it along the ray, the environment that way; one scattering every way alike, its mean.
    vec3 light = fog.sky.ambient.rgb;
    if (fog.sky.eye.w > 0.5) {
        light = mix(light, sfeEnvironment(environment, dir) * fog.view.y, clamp(g, 0.0, 1.0));
    }
    if (fog.sky.toKey.w > 0.5) {
        light += fog.sky.keyRadiance.rgb * sfePhase(dot(dir, fog.sky.toKey.xyz), g);
    }
    for (int i = 0; i < int(fog.view.z); ++i) {
        light += fog.otherRadiance[i].rgb * sfePhase(dot(dir, fog.otherToLight[i].xyz), g);
    }
    return light;
}

// The density a medium's noise gives it where the ray is four of its pattern's sizes out, against its own.
float sfeMediumNoise(SfeMedium m, vec3 eye, vec3 dir, float reach) {
    float scale = m.noiseScale.x;
    if (scale <= 0.0 || m.noise.w <= 0.0) return 1.0;
    vec3 at = eye + dir * min(reach, 4.0 * scale) - m.noise.xyz * fog.sky.keyRadiance.w;
    // Read across the layer's axis, so its pattern lies along its plane; a shell's and a box's across the world's Y.
    vec3 axis = int(m.axisShape.w + 0.5) == 0 ? m.axisShape.xyz : vec3(0.0, 1.0, 0.0);
    vec3 u = normalize(abs(axis.y) < 0.99 ? cross(axis, vec3(0.0, 1.0, 0.0)) : cross(axis, vec3(1.0, 0.0, 0.0)));
    vec3 v = cross(axis, u);
    return 1.0 + m.noise.w * (2.0 * sfeFbm(vec2(dot(at, u), dot(at, v)) / scale, 3) - 1.0);
}

void main() {
    vec2 uv = vNdc * 0.5 + 0.5;
    vec3 camera = fog.sky.eye.xyz;
    vec3 surface = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    bool background = dot(surface, surface) <= 1e-6;
    bool environmentShown = fog.sky.eye.w > 0.5;
    float reach = background ? max(fog.view.x, kBackgroundDistance) : distance(surface, camera);
    vec3 dir = (surface - camera) / max(reach, 1e-5);
    if (background) {
        vec4 far = fog.sky.invViewProj * vec4(vNdc, 0.5, 1.0);
        dir = normalize(far.xyz / far.w);
    }
    bool grid = fog.light.w > 0.0;
    vec3 source = vec3(0.0);
    float tau = 0.0;
    for (int i = 0; i < int(fog.view.w); ++i) {
        SfeMedium m = fog.media[i];
        if (m.optical.z + m.optical.w <= 0.0) continue;
        float path = background ? sfeMediumToBackground(m, camera, dir, reach) : sfeMediumLength(m, camera, dir, reach);
        if (path <= 0.0) continue;
        path *= sfeMediumNoise(m, camera, dir, reach);
        tau += path * (m.optical.z + m.optical.w);
        source += path * m.optical.z * m.tintPhase.rgb * sfeMediumLight(dir, m.tintPhase.w);
    }
    {
        vec3 colour;
        float g;
        float depth = sfeUserMedium(camera, dir, reach, colour, g);
        if (depth > 0.0) {
            source += depth * colour * sfeMediumLight(dir, g);
            tau += depth;
        }
    }
    // Past three quarters of the far plane the scene fades into the environment behind it, all of it at the plane.
    float fade = environmentShown && !background ? smoothstep(fog.view.x * 0.75, fog.view.x * 0.98, reach) : 0.0;
    float transmission = exp(-tau);
    // What reaches the air there of the light, as the application has it.
    vec3 reaches = tau > 0.0 || grid ? sfeUserMediumLight(camera, dir, reach) : vec3(1.0);
    vec3 radiance = tau > 0.0 ? source * reaches / tau * (1.0 - transmission) : vec3(0.0);
    if (fade > 0.0) {
        vec3 behind = sfeEnvironment(environment, dir) * fog.view.y;
        radiance = mix(radiance, behind, fade);
        transmission *= 1.0 - fade;
    }
    if (grid) {
        vec2 lit = sfeVolumeLight(uv, background ? fog.light.w : min(reach, fog.light.w));
        // The key light's shafts, over the media's own light: they dim what is behind the air, not the air.
        radiance += lit.x * fog.light.rgb * reaches;
        transmission *= lit.y;
    }
    FragColor = vec4(radiance, transmission);
}
