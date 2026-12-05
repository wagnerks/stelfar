#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_water.glsl"
// The eye under the water: everything seen through the water the view crosses, up to the surface where it looks up
// through it, fading into the water's own colour, the shallow one turning to the deep one the further it is and the
// deeper the eye; the bottom netted with caustics; the sun's shafts slanting down through it; specks drifting in it and
// bubbles rising; the picture wavering a little. Only for the pixels whose view starts under the surface: with the eye
// at the surface the screen is cut along the water line, a dark meniscus on the cut, and above it the air is left as it is.
layout(location = 0) in vec2 TexCoords;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 15), std140) uniform WaterBlock {
    SFE_WATER_PARAMS
} water;
#include "sfe_waves.glsl"

layout(SFE_SET(0, 6)) uniform sampler2D sceneColor;
layout(SFE_SET(0, 7)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 20)) uniform sampler2D skyLut;

const float PI = 3.14159265;
// The water's glow around a swimmer, over what its colour gives the surface seen from above.
const float kUnderGlow = 0.85;

// What an application makes of its water (sfe_user_water.glsl; the engine's defaults leave it as it is).
#include "sfe_user_water.glsl"

// Where a ray from `eye` along `dir` passes within `radius` of `point` before `far`: 1 on it, falling off over a pixel.
float sfeDot(vec3 eye, vec3 dir, vec3 point, float radius, float far, float pixelPerMetre) {
    vec3 to = point - eye;
    float along = dot(to, dir);
    if (along <= 0.05 || along >= far) {
        return 0.0;
    }
    float off = length(to - dir * along);
    float pixels = (radius - off) * pixelPerMetre / along;
    return clamp(pixels + 0.5, 0.0, 1.0);
}

// The specks and bubbles the view crosses on its first `far` metres: one of each in some of the cells of a grid in the
// world (`cell` metres), walked cell by cell along the ray. x the specks' cover, y the bubbles' rims.
vec2 sfeDrift(vec3 eye, vec3 dir, float far, float seconds, float pixelPerMetre, float level) {
    const float kCell = 0.9;
    const int kSteps = 20;
    vec3 p = eye / kCell;
    ivec3 cell = ivec3(floor(p));
    vec3 stepDir = sign(dir);
    vec3 inv = 1.0 / max(abs(dir), vec3(1e-5));
    vec3 next = (stepDir * (vec3(cell) - p) + stepDir * 0.5 + 0.5) * inv;
    vec2 seen = vec2(0.0);
    for (int i = 0; i < kSteps; ++i) {
        uint h = sfeCellHash(cell.xz + ivec2(cell.y * 7919, cell.y * 104729));
        vec3 r = vec3(float(h & 0x3ffu), float((h >> 10u) & 0x3ffu), float((h >> 20u) & 0x3ffu)) / 1023.0;
        // A speck: drifting slowly round where it hangs.
        vec3 speck = (vec3(cell) + 0.15 + 0.7 * r) * kCell
            + 0.12 * vec3(sin(seconds * 0.3 + r.x * 9.0), sin(seconds * 0.23 + r.y * 7.0), cos(seconds * 0.27 + r.z * 5.0));
        seen.x = max(seen.x, sfeDot(eye, dir, speck, 0.004 + 0.004 * r.y, far, pixelPerMetre) * (0.4 + 0.6 * r.z));
        // A bubble in one cell of six, rising through it and out at the top, wobbling as it goes; none above the surface.
        if (r.x > 0.83) {
            float rise = fract(seconds * (0.25 + 0.2 * r.z) + r.y);
            vec3 bubble = (vec3(cell) + vec3(0.2 + 0.6 * r.z, rise, 0.2 + 0.6 * r.y)) * kCell
                + 0.04 * vec3(sin(seconds * 6.0 + r.z * 20.0), 0.0, cos(seconds * 5.0 + r.y * 20.0));
            if (bubble.y < level) {
                float radius = 0.006 + 0.012 * r.z;
                float disc = sfeDot(eye, dir, bubble, radius, far, pixelPerMetre);
                float inner = sfeDot(eye, dir, bubble, radius * 0.6, far, pixelPerMetre);
                seen.y = max(seen.y, disc - 0.7 * inner);
            }
        }
        // On to the next cell the ray enters.
        if (next.x < next.y && next.x < next.z) {
            if (next.x * kCell > far) break;
            cell.x += int(stepDir.x);
            next.x += inv.x;
        }
        else if (next.y < next.z) {
            if (next.y * kCell > far) break;
            cell.y += int(stepDir.y);
            next.y += inv.y;
        }
        else {
            if (next.z * kCell > far) break;
            cell.z += int(stepDir.z);
            next.z += inv.z;
        }
    }
    return seen;
}

// The sun's shafts the view crosses on its first `far` metres: where the light the waves focus comes down through the
// water, brightest just under the surface and fading as it goes down and as the view goes on.
float sfeShafts(vec3 eye, vec3 dir, float far, float level, vec3 down, float seconds, float sight) {
    const int kSteps = 12;
    float reach = min(far, sight);
    float step = reach / float(kSteps);
    float lit = 0.0;
    // Off the pixel's own place, so the steps do not band.
    float jitter = sfeHash12(gl_FragCoord.xy * 0.37 + fract(seconds) * 17.0);
    for (int i = 0; i < kSteps; ++i) {
        float s = (float(i) + jitter) * step;
        vec3 p = eye + dir * s;
        float under = level - p.y;
        if (under <= 0.0) {
            continue;
        }
        // Back up the sunlight to where it came through the surface: the shafts are the caustics' net, a coarse one, the
        // light the waves focus coming down in sheets under its lines.
        vec2 at = (p.xz - down.xz / max(-down.y, 0.2) * under) / 2.5;
        at += (vec2(sfeValueNoise(at * 0.4 + seconds * 0.05), sfeValueNoise(at * 0.4 + 5.1 - seconds * 0.04)) - 0.5) * 1.2;
        float shaft = 1.0 - smoothstep(0.0, 0.09, sfeCausticEdge(at, seconds * 0.35));
        lit += shaft * exp(-under / (0.35 * sight)) * exp(-s / sight);
    }
    return lit * step / sight * 2.0;
}

void main() {
    float seconds = water.sunColor.w;
    vec3 toSun = water.toSun.xyz;
    vec3 sun = water.sunColor.rgb;
    vec3 eye = water.cameraPos.xyz;

    vec2 uv0 = gl_FragCoord.xy * water.look.yz;
    // Where the pixel's view starts: on the near plane, which is what is in the water or out of it.
    vec4 nearView = matrices.invProjection * vec4(uv0 * 2.0 - 1.0, -1.0, 1.0);
    vec3 near = (matrices.invView * vec4(nearView.xyz / nearView.w, 1.0)).xyz;
    // The surface there: its level over the eye, raised and lowered by the waves from what they are over the eye.
    float level = water.surface.y + sfeWaveHeight(near.xz, water.surf.z, seconds, 0.0) - water.current.w;
    float below = level - near.y;
    // Pixels along the cut: a dark meniscus a few pixels wide, where the water clings to the lens.
    float across = below / max(fwidth(below), 1e-5);
    float meniscus = 1.0 - smoothstep(1.0, 3.0, abs(across));
    if (below < 0.0 && meniscus <= 0.0) {
        FragColor = vec4(texture(sceneColor, uv0).rgb, 1.0);
        return;
    }

    // The wavering: slow, and a few pixels at most.
    vec2 uv = uv0 + vec2(sin(uv0.y * 23.0 + seconds * 1.9), cos(uv0.x * 19.0 + seconds * 1.6)) * 0.0025;
    uv = clamp(uv, water.look.yz, 1.0 - water.look.yz);

    vec4 viewPos = matrices.invProjection * vec4(uv * 2.0 - 1.0, 1.0, 1.0);
    vec3 dir = normalize((matrices.invView * vec4(viewPos.xyz / viewPos.w, 0.0)).xyz);
    vec3 scene = texture(sceneColor, uv).rgb;
    vec3 at = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    bool nothing = dot(at, at) < 1e-6;
    float distanceTo = nothing ? 1e4 : distance(at, eye);
    // Up to the surface, where the view leaves the water (what is past it the water pass drew as seen from below).
    float toSurface = dir.y > 1e-4 ? max(level - eye.y, 0.0) / dir.y : 1e4;
    float path = min(distanceTo, toSurface);

    // The water round the eye as an application leaves it (sfe_user_water.glsl).
    SfeWaterPlace place = sfeWaterPlace(water.shallow, water.deep, water.foamLook, water.look.x);
    sfeUserWater(eye.xz, place);
    // Metres the eye sees: as far as the look says, less the murkier the water than the look's clear water.
    float sight = max(water.underLook.x * min(place.clarity / max(water.look.x, 0.05), 1.0), 0.3);
    vec3 skyLight = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0)) * water.cameraPos.w * PI;
    float eyeDepth = max(level - eye.y, 0.0);
    if (!nothing && distanceTo < toSurface) {
        // What lies in the water was lit as if in the air: the sunlight reaching it has crossed the water above it, and
        // the waves net it with caustics.
        float under = max(level - at.y, 0.0);
        scene *= sfeWaterThrough(place, under)
            * sfeCausticLight(at, level, toSun, seconds, 2.0 + 3.0 * place.depth, water.lightLook.x, water.lightLook.y, length(fwidth(at)), water.shoreLook.x);
        // Darker the deeper it lies, as much as the look's under dark asks: the light reaching it dimmed on its way down.
        scene *= mix(1.0, exp(-under / (1.5 * place.depth + 0.5)), water.underTone.z);
    }
    // The water's colour round the eye: the shallow one near the surface, the deep one down deep and far off; the deeper
    // the eye, the darker.
    float fog = 1.0 - exp(-path / sight);
    vec3 colour = mix(sfeWaterColour(place, eyeDepth), place.deep, smoothstep(0.05, 0.6, fog));
    vec3 body = sfeWaterLit(colour, sun, toSun, skyLight) * kUnderGlow * exp(-eyeDepth / (4.0 * place.depth));
    // As much as the look's under dark asks: bright towards the surface overhead, where the light comes in, dark down and
    // off into the deep.
    if (water.underTone.z > 0.0) {
        vec3 overhead = sfeWaterLit(mix(sfeWaterColour(place, eyeDepth + place.depth), vec3(1.0), 0.25), sun, toSun, skyLight) * 1.3;
        vec3 downward = sfeWaterLit(place.deep, sun, toSun, skyLight) * 0.3;
        vec3 toned = mix(downward, overhead, pow(smoothstep(-0.1, 1.0, dir.y), 1.5)) * exp(-eyeDepth / (4.0 * place.depth));
        body = mix(body, toned, water.underTone.z);
    }
    vec3 color = mix(scene, body, fog);
    // The sun up through the surface: a bright disc where it comes in, bent towards straight up, and its glow round it.
    if (toSun.y > 0.0 && water.underTone.w > 0.0) {
        vec3 fromSun = -refract(-toSun, vec3(0.0, 1.0, 0.0), 1.0 / 1.33);
        float towards = max(dot(dir, fromSun), 0.0);
        color += sun * mix(place.shallow, vec3(1.0), 0.5) * (pow(towards, 400.0) * 4.0 + pow(towards, 12.0) * 0.25)
            * water.underTone.w * exp(-eyeDepth / (4.0 * place.depth));
    }

    // The sun's shafts, bent down into the water as it enters it.
    if (toSun.y > 0.0 && water.underLook.y > 0.0) {
        vec3 down = refract(-toSun, vec3(0.0, 1.0, 0.0), 1.0 / 1.33);
        // In the water's own light, and the more the nearer the view looks into the sun: the water throws the light it
        // takes in mostly on forwards.
        float forward = mix(0.25, 1.6, pow(max(dot(dir, -down), 0.0), 3.0));
        vec3 light = sun * mix(sfeWaterColour(place, eyeDepth + place.depth), vec3(1.0), 0.3);
        color += light * sfeShafts(eye, dir, path, level, down, seconds, sight) * forward * water.underLook.y;
    }
    // What drifts in it, in the water's light.
    if (water.underLook.z > 0.0 || water.underLook.w > 0.0) {
        float pixelPerMetre = 0.5 / (water.look.z * max(abs(matrices.invProjection[1][1]), 1e-4));
        vec2 drift = sfeDrift(eye, dir, min(path, 0.6 * sight), seconds, pixelPerMetre, level);
        vec3 light = sfeWaterLit(mix(place.shallow, vec3(1.0), 0.6), sun, toSun, skyLight) * 1.5;
        color = mix(color, light, clamp(drift.x * water.underLook.z, 0.0, 1.0) * 0.6);
        color = mix(color, light * 1.4, clamp(drift.y * water.underLook.w, 0.0, 1.0));
    }

    if (below < 0.0) {
        color = scene;
    }
    color = mix(color, color * 0.25, meniscus);
    FragColor = vec4(color, 1.0);
}
