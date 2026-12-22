#version 450 core
#include "sfe.glsl"
#include "sfe_particle_light.glsl"
#include "sfe_particle.glsl"
#include "sfe_environment.glsl"
#include "sfe_speck.glsl"
// Every speck over the picture after TAA (ParticleSpritePass), as sfe_speck.glsl lays them out and lights them: the
// motes and the sparks among the particles (instances below sprite.counts.z, one a particle), then the fields' specks
// round the camera, each worked out by the application (sfeUserFieldSpeck). Chips and drops are not drawn here.
layout(location = 0) in vec2 aPos;

layout(SFE_SET(0, 1), std430) readonly buffer SfeParticles {
    SfeParticle particles[];
};
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 8)) uniform sampler2DArrayShadow shadowMap;
layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[6];
};
layout(SFE_SET(0, 15), std140) uniform SpriteBlock {
    SfeSpriteBlock sprite;
};
// The scene as the G-buffer drew it: what a field's speck may land on.
layout(SFE_SET(0, 4)) uniform sampler2D sceneDepth;
#include "sfe_sun_visible.glsl"
#define SFE_SPECK_VERTEX
#include "sfe_user_speck.glsl"

layout(location = 0) out vec2 vUv;
layout(location = 1) out vec3 vLight;  // added, premultiplied
layout(location = 2) out float vCover; // how much of what is behind it it hides
layout(location = 3) out float vDepth; // its distance along the view, for fading where it meets what is behind
layout(location = 4) out float vSoft;  // over how far it fades there, metres
layout(location = 5) out vec4 vScreen; // where it is in the picture, for what is behind it there
layout(location = 6) flat out uint vOutline;
layout(location = 7) out vec4 vShape;

// How far back along its way a spark is streaked: its way over this many seconds.
const float kStreak = 0.025;

void hide() {
    gl_Position = kSfeParticleHidden;
    vUv = vec2(0.0);
    vLight = vec3(0.0);
    vCover = 0.0;
    vDepth = 0.0;
    vSoft = 1.0;
    vScreen = vec4(0.0, 0.0, 0.0, 1.0);
    vOutline = kSfeSpeckRound;
    vShape = vec4(0.0);
}

// A mote or a spark as a speck: a mote a puff coming in quickly, then thinning out as it grows; a spark its own light,
// streaked back along its way, flaring and dimming as it burns down.
SfeSpeck particleSpeck(SfeParticle p) {
    SfeSpeck s = sfeSpeckNone();
    bool mote = sfeParticleIs(p, kSfeParticleMote);
    bool spark = sfeParticleIs(p, kSfeParticleSpark);
    if (p.velLife.w <= 0.0 || !(mote || spark)) {
        return s;
    }
    float spent = sfeParticleSpent(p);
    s.at = p.posAge.xyz;
    s.size = sfeParticleSize(p);
    s.shape = vec4(spent, p.shape.w, 0.0, 0.0);
    if (spark) {
        if (dot(p.velLife.xyz, p.velLife.xyz) > 1e-4) {
            vec3 back = p.velLife.xyz * kStreak;
            s.at -= back * 0.5;
            s.along = back * 0.5 + normalize(back) * s.size * 0.5;
        }
        float flicker = 0.75 + 0.25 * sin(p.posAge.w * 40.0 + p.shape.w * 60.0);
        s.glow = p.colour.rgb * flicker * (1.0 - spent);
        s.amount = 1.0;
    }
    else {
        s.amount = p.colour.a * smoothstep(0.0, 0.12, spent) * (1.0 - spent) * (1.0 - spent);
        s.albedo = p.colour.rgb;
        s.cover = 1.0;
        s.diffuse = 1.0;
        s.outline = uint(p.detail.x + 0.5);
    }
    return s;
}

// What `s` gives off towards the eye, along `fromEye` to it, as sfe_speck.glsl says.
vec3 speckLight(SfeSpeck s, vec3 fromEye) {
    vec3 light = s.glow;
    if (s.diffuse <= 0.0 && s.scatter <= 0.0) {
        return light;
    }
    float sun = sfeSunVisible(s.at, int(sprite.sunFrom.x + 0.5), int(sprite.view.z + 0.5));
    vec3 key = sprite.sky.keyRadiance.rgb * sprite.view.w * sun;
    vec3 lit = key * (s.diffuse * 0.5 + s.scatter * sfeSpeckForward(fromEye, sprite.sky.toKey.xyz))
             + sprite.sky.ambient.rgb * 0.5 * s.diffuse;
    for (uint i = 0u; i < sprite.counts.y; ++i) {
        SfePointLight lamp = sprite.lights[i];
        if (lamp.Type == 2) {
            vec3 toLight = -lamp.Direction;
            lit += lamp.Color * (s.diffuse * 0.5 + s.scatter * sfeSpeckForward(fromEye, toLight));
            continue;
        }
        vec3 toLight;
        float reach = sfePointLightReach(lamp, s.at, toLight);
        if (reach > 0.0) {
            // A lamp's Color is the key's radiance times pi, as the lit scene takes them (deferred_shading.fs).
            lit += lamp.Color * reach * (1.0 / 3.14159265) * (s.diffuse * 0.5 + s.scatter * sfeSpeckForward(fromEye, toLight));
        }
    }
    return light + s.albedo * lit;
}

void main() {
    uint id = uint(SFE_INSTANCE_ID);
    SfeSpeck s = sfeSpeckNone();
    if (id < sprite.counts.z) {
        s = particleSpeck(particles[id]);
    }
    else {
        for (uint f = 0u; f < sprite.counts.x; ++f) {
            uvec4 kind = sprite.fields[f].kind;
            if (id >= kind.z && id < kind.z + kind.y) {
                s = sfeUserFieldSpeck(sprite.fields[f], id - kind.z);
                break;
            }
        }
    }
    if (s.amount <= 0.0 || s.size <= 0.0) {
        hide();
        return;
    }

    vec3 eye = matrices.invView[3].xyz;
    vec3 toEye = eye - s.at;
    float distance = length(toEye);
    toEye /= max(distance, 1e-6);
    // Thinned out as the eye comes into it, rather than filling the picture.
    s.amount *= smoothstep(0.25 * s.size, 0.75 * s.size, distance);
    // Never under kSfeSpeckPixels across: drawn that wide, as much fainter as it is thinner.
    vec4 middle = matrices.PVNoJitter * vec4(s.at, 1.0);
    if (middle.w <= 0.05) {
        hide();
        return;
    }
    float pixels = s.size * matrices.projection[1][1] * sprite.view.y * 0.5 / middle.w;
    if (pixels < kSfeSpeckPixels) {
        s.amount *= max(pixels / kSfeSpeckPixels, s.faintest);
        s.size *= kSfeSpeckPixels / max(pixels, 1e-6);
    }

    vec3 world;
    if (dot(s.along, s.along) > 1e-12) {
        // Along its way and across it, turned about its way to the eye.
        vec3 side = normalize(cross(s.along, toEye)) * s.size * 0.5;
        world = s.at + side * aPos.x + s.along * aPos.y;
    }
    else {
        world = s.at + (matrices.invView[0].xyz * aPos.x + matrices.invView[1].xyz * aPos.y) * s.size * 0.5;
    }
    vec4 clip = matrices.PVNoJitter * vec4(world, 1.0);
    if (clip.w <= 0.05) {
        hide();
        return;
    }
    gl_Position = clip;
    SFE_SCENE_CLIP(gl_Position);
    vScreen = clip;

    vLight = speckLight(s, -toEye) * s.amount;
    vCover = s.cover * s.amount;
    vUv = aPos;
    vDepth = -(matrices.view * vec4(s.at, 1.0)).z;
    vSoft = max(s.size * 0.5, 0.02);
    vOutline = s.outline;
    vShape = s.shape;
}
