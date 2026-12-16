#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_medium.glsl"
#include "sfe_volume_light.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor; // rgb the light added, a what is left of the image behind

layout(SFE_SET(0, 7)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 20)) uniform sampler2D skyLut;

layout(SFE_SET(0, 15), std140) uniform MediaBlock {
    SFE_SKY_PARAMS
    vec4 view; // far plane, has environment, reference height, count
    vec4 light; // directional radiance and shadow grid reach
    SfeMedium media[18];
} fog;

const float PI = 3.14159265;
const float kSkyDistance = 4000.0;
#include "sfe_user_mist.glsl"

void main() {
    vec2 uv = vNdc * 0.5 + 0.5;
    vec3 camera = fog.cameraPos.xyz;
    vec3 surface = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    bool background = dot(surface, surface) <= 1e-6;
    bool environment = fog.view.y > 0.5;
    float reach = background ? max(fog.view.x, kSkyDistance) : distance(surface, camera);
    vec3 dir = (surface - camera) / max(reach, 1e-5);
    if (background) {
        vec4 clip = vec4(vNdc, 0.5, 1.0);
        vec4 farPoint = environment ? fog.invViewProj * clip : matrices.invProjection * clip;
        dir = normalize(farPoint.xyz / farPoint.w);
        if (!environment) dir = mat3(matrices.invView) * dir;
    }

    vec3 ambient = vec3(1.0);
    if (environment) {
        vec3 horizon = sfeSkyRadiance(skyLut, vec3(dir.x, 0.08, dir.z));
        vec3 overhead = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0));
        ambient = mix(horizon, overhead, 0.35) * (1.1 * fog.cameraPos.w);
    }
    float mu = dot(dir, fog.toSun.xyz);
    vec3 direct = fog.sunColor.rgb * (environment ? 0.35 * max(fog.toSun.y + 0.1, 0.0) : 1.0);
    vec3 source = vec3(0.0);
    float tau = 0.0;
    float legacyReach = min(reach, kSkyDistance);
    float level = fog.view.z;
    if (dir.y < 0.0) legacyReach = min(legacyReach, max(camera.y - level, 0.0) / -dir.y);
    for (int i = environment ? 0 : 2; i < int(fog.view.w); ++i) {
        SfeMedium m = fog.media[i];
        if (m.optical.z + m.optical.w <= 0.0) continue;
        float path = sfeMediumLength(m, camera, dir, i < 2 ? legacyReach : reach);
        if (path <= 0.0) continue;
        if (i == 0) {
            vec2 drift = fog.wind.xz * fog.sunColor.w * (0.3 + 0.9 * fog.wind.y);
            vec2 at = camera.xz + dir.xz * min(legacyReach, 600.0) - drift;
            path *= mix(0.3, 1.7, sfeFbm(at * 0.008, 3));
        }
        if (i == 1 && background) path *= 1.0 - smoothstep(0.0, 0.32, dir.y);
        tau += path * (m.optical.z + m.optical.w);
        source += path * m.optical.z * m.tintPhase.rgb * (ambient + direct * sfePhase(mu, m.tintPhase.w));
    }
    vec3 glow = direct * sfePhase(mu, 0.55);
    float fade = 0.0;
    if (environment) {
        vec3 tint;
        float sun;
        float depth = sfeUserMist(camera, dir, legacyReach, max(camera.y-level, 0.0), level, tint, sun);
        source += depth * tint * (ambient + sun * glow);
        tau += depth;
        if (!background) fade = smoothstep(fog.view.x * 0.75, fog.view.x * 0.98, reach);
    }
    float transmission = exp(-tau) * (1.0 - fade);
    vec3 radiance = tau > 0.0 ? source / tau : ambient + glow;
    radiance *= 1.0 - transmission;
    if (fog.light.w > 0.0) {
        vec2 grid = sfeVolumeLight(uv, background ? fog.light.w : min(reach, fog.light.w));
        radiance = grid.y * radiance + grid.x * fog.light.rgb;
        transmission *= grid.y;
    }
    FragColor = vec4(radiance, transmission);
}
