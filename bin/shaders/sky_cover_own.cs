#version 450 core
#include "sfe.glsl"
#include "sfe_sky_cover_push.glsl"
// The share of the sky's light left by what stands over the scene (sfe_sky_cover.glsl) at the pixels that walk their own
// rays (SkyCoverRaysPass): those none of whose texels of the rays walked for every second (or fourth) pixel starts near
// enough (sfe_sky_cover_rays.glsl), inside the square the lighting takes the cover over, each weighing its rays by its own
// facing; -1 at every other pixel.
// They are few and scattered: a needle's edge, a blade before a far crown. A work group first finds those of its tile, then
// its first invocations walk one each and the rest are done: a tile holds the card for as many walks as it has, not for one
// in every group of pixels one of which has it.
layout(local_size_x = 32, local_size_y = 16) in;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2DShadow skyCoverMap;
layout(SFE_SET(0, 3), r16f) uniform writeonly image2D own;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

SFE_PUSH_BLOCK PushConstants {
    SfeSkyCoverMap pc;
};

#define SFE_SKY_COVER_MATRIX pc.matrix
#include "sfe_sky_cover_map.glsl"
#include "sfe_sky_cover_rays.glsl"

shared uint sWalked[32 * 16]; // the tile's pixels that walk, x and y in 16 bits each
shared uint sCount;

vec3 placeOf(ivec2 pixel) {
    return sfeScenePosition(sceneDepth, (vec2(pixel) + 0.5) / vec2(textureSize(sceneDepth, 0)), matrices.invProjection, matrices.invView);
}

bool walksItsOwn(ivec2 pixel) {
    const vec3 nSample = texelFetch(gNormal, pixel, 0).rgb;
    if (dot(nSample, nSample) < 0.01) {
        return false;
    }
    const vec2 onMap = (pc.matrix * vec4(placeOf(pixel), 1.0)).xy;
    if (max(abs(onMap.x), abs(onMap.y)) >= 0.95) {
        // Where the lighting fades the cover out to none (deferred_shading.fs).
        return false;
    }
    ivec2 texels[4];
    float around[4];
    float near[4];
    sfeSkyCoverAround(pixel, texels, around, near);
    return max(max(around[0], around[1]), max(around[2], around[3])) < kSfeSkyCoverOwnWalk;
}

void main() {
    if (gl_LocalInvocationIndex == 0u) {
        sCount = 0u;
    }
    memoryBarrierShared();
    barrier();

    const ivec2 pixel = ivec2(gl_GlobalInvocationID.xy);
    if (all(lessThan(pixel, imageSize(own)))) {
        if (walksItsOwn(pixel)) {
            sWalked[atomicAdd(sCount, 1u)] = uint(pixel.x) | uint(pixel.y) << 16;
        }
        else {
            imageStore(own, pixel, vec4(-1.0));
        }
    }
    memoryBarrierShared();
    barrier();

    if (gl_LocalInvocationIndex < sCount) {
        const uint packedAt = sWalked[gl_LocalInvocationIndex];
        const ivec2 at = ivec2(int(packedAt & 0xFFFFu), int(packedAt >> 16));
        const vec3 Normal = normalize(texelFetch(gNormal, at, 0).rgb);
        // Asked a little off the surface, as the rays walked for the texels are, so a leaf is not its own cover.
        const vec3 from = placeOf(at) + Normal * 0.1;
        imageStore(own, at, vec4(sfeSkyCoverOpen(from.x, from.y, from.z, Normal.x, Normal.y, Normal.z, pc.cover.x)));
    }
}
