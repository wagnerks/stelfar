#version 450 core
#include "sfe.glsl"
#include "sfe_sky_cover_push.glsl"
#include "sfe_lod.glsl"
// The rays of what stands over the scene (sfe_sky_cover.glsl) walked for every second pixel each way, every fourth from
// 2160 lines (SkyCoverRaysPass, sfeHalfSizePixels): texel t for the pixel `stride` t, out of its surface as the lighting asks them (a little off it, along its normal), each ray's
// openness in 6 bits, five rays to a word. The lighting weighs them with each pixel's own normal, from the texels round it
// on its surface, so a surface's facing is its own pixel's and only where its rays start is a pixel off: the walk, 18
// rays of up to 8 taps of the map, is the dearest part of the light, and a quarter as many of them do.
layout(local_size_x = 8, local_size_y = 8) in;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2DShadow skyCoverMap;
layout(SFE_SET(0, 3), rgba32ui) uniform writeonly uimage2D rays;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

SFE_PUSH_BLOCK PushConstants {
    SfeSkyCoverMap pc;
};

#define SFE_SKY_COVER_MATRIX pc.matrix
#include "sfe_sky_cover_map.glsl"

// The rays of the texel `t`, five to a word.
uvec4 raysOf(ivec2 t) {
    const ivec2 pixel = min(t * int(sfeHalfSizePixels(float(textureSize(sceneDepth, 0).y))),
        textureSize(sceneDepth, 0) - 1);
    const vec3 nSample = texelFetch(gNormal, pixel, 0).rgb;
    if (dot(nSample, nSample) < 0.01) {
        // The sky: nothing to light, and the lighting weighs no texel of it.
        return uvec4(0u);
    }
    const vec3 Normal = normalize(nSample);
    const vec2 uv = (vec2(pixel) + 0.5) / vec2(textureSize(sceneDepth, 0));
    const vec3 at = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    const vec2 onMap = (pc.matrix * vec4(at, 1.0)).xy;
    if (max(abs(onMap.x), abs(onMap.y)) >= 0.95) {
        // Past where the lighting fades the cover out towards the map's edge (deferred_shading.fs): all the sky.
        return uvec4(0x3FFFFFFFu);
    }
    // Asked a little off the surface, so a leaf is not its own cover.
    const vec3 from = at + Normal * 0.1;
    uvec4 words = uvec4(0u);
    for (uint ray = 0u; ray < SFE_SKY_COVER_RAYS; ++ray) {
        const uint quantum = sfeSkyCoverQuantum(sfeSkyCoverRay(ray, from.x, from.y, from.z, pc.cover.x));
        words[ray / 5u] |= quantum << ((ray % 5u) * 6u);
    }
    return words;
}

void main() {
    const ivec2 t = ivec2(gl_GlobalInvocationID.xy);
    if (all(lessThan(t, imageSize(rays)))) {
        imageStore(rays, t, raysOf(t));
    }
}
