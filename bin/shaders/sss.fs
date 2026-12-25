#version 450 core
#include "sfe.glsl"
#include "sfe_sss_block.glsl"
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D sceneHdr;
layout(SFE_SET(0, 1)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 2)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
// How much the surface scatters, as the G-buffer wrote it: a normal shortened by up to half.
layout(SFE_SET(0, 3)) uniform sampler2D gNormal;

layout(SFE_SET(0, 15), std140) uniform PushConstants {
    SfeSssBlock params;
};

// How much of the light comes out where it went in, and how much of it so far round that, a tap's metres (params.radius) apart: at
// none, one, two and three of them, by colour; between them it goes evenly, past three it is gone at kReach.
const vec3 kStays = vec3(0.435, 0.700, 0.888);
const vec3 kGoes[4] = vec3[](
    vec3(0.281, 0.190, 0.078),
    vec3(0.281, 0.190, 0.078),
    vec3(0.116, 0.031, 0.007),
    vec3(0.033, 0.003, 0.000)
);
const float kReach = 3.5;
const int kTaps = 24;

float scattersAt(vec2 uv) {
    return sfeScatters(texture(gNormal, uv).xyz, texture(gMaterial, uv).r);
}

// The light that goes in under the skin comes out again round where it went in, the red furthest: the picture spread
// over the skin by so many of params.radius metres, so a shadow's edge on it is as soft seen close as from afar. In pixels
// it was a few millimetres close up, and the edge sharp. Taken only from what scatters too (not the shirt by
// the neck) and lies on the same surface (not the cheek behind an ear). The sun's shadow on it is spread as far
// (sfe_sun_shadow.glsl): this spreads the colour, which keeps most of its blue and green where it is.
void main() {
    vec4 lit = texture(sceneHdr, TexCoords); // its alpha handed on: how much of it is the environment mirrored (ssr.fs)
    vec3 center = lit.rgb;
    // The mask first: most of a frame does not scatter, and the position costs a matrix product.
    float mask = scattersAt(TexCoords);
    if (mask < 0.01 || params.strength < 0.001) {
        FragColor = vec4(center, lit.a);
        return;
    }
    vec3 world = sfeScenePosition(sceneDepth, TexCoords, matrices.invProjection, matrices.invView);
    if (dot(world, world) < 1e-6) {
        FragColor = vec4(center, lit.a);
        return;
    }

    // params.radius metres across the screen here, in UV.
    float depth = max(abs((matrices.view * vec4(world, 1.0)).z), 1e-3);
    vec2 texel = params.radius * 0.5 * abs(vec2(matrices.projection[0][0], matrices.projection[1][1])) / depth;
    float reach = 4.0 * params.radius;

    // Taps round about, each farther than the last and a golden angle on from it, turned otherwise in each pixel and frame: in rows at even steps, as
    // they were, what is bright by a dark hollow (a lid's edge in the sun by the eye's corner) lay in it as so many pale copies.
    float noise = sfeResolvedNoise(gl_FragCoord.xy, SFE_JITTER);
    vec3 acc = center * kStays;
    vec3 wsum = kStays;
    for (int i = 0; i < kTaps; ++i) {
        float far = (float(i) + noise) / float(kTaps) * kReach;
        float turn = 2.39996323 * float(i) + 6.2831853 * noise;
        vec2 uv = TexCoords + far * vec2(cos(turn), sin(turn)) * texel;
        vec3 there = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
        float same = exp(-dot(there - world, there - world) / (reach * reach)) * scattersAt(uv);
        int ring = min(int(far), 3);
        vec3 goes = ring < 3 ? mix(kGoes[ring], kGoes[ring + 1], far - float(ring)) : kGoes[3] * (kReach - far) / (kReach - 3.0);
        vec3 w = goes * same * (kReach / float(kTaps));
        acc += texture(sceneHdr, uv).rgb * w;
        wsum += w;
    }
    vec3 blurred = acc / max(wsum, vec3(1e-4));
    vec3 outc = mix(center, blurred, clamp(mask * params.strength, 0.0, 1.0));
    FragColor = vec4(outc, lit.a);
}
