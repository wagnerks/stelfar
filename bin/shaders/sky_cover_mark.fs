#version 450 core
#include "sfe.glsl"
// The pixels that walk their own rays of what stands over the scene (SkyCoverRaysPass): those none of whose texels of the
// rays walked for every second (or fourth) pixel starts near enough (sfe_sky_cover_rays.glsl), inside the square the lighting takes the
// cover over. Marked by the nearest depth there is, for the walk after (sky_cover_walk.fs) to be shaded there alone; the
// rest is left as cleared.
layout(location = 0) out vec4 Own;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

SFE_PUSH_BLOCK PushConstants {
    mat4 matrix; // world to the map
    vec4 cover;  // x the lift
} pc;

#include "sfe_sky_cover_rays.glsl"

void main() {
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const vec3 nSample = texelFetch(gNormal, pixel, 0).rgb;
    if (dot(nSample, nSample) < 0.01) {
        discard;
    }
    const vec3 at = sfeScenePosition(sceneDepth, (vec2(pixel) + 0.5) / vec2(textureSize(sceneDepth, 0)), matrices.invProjection, matrices.invView);
    const vec2 onMap = (pc.matrix * vec4(at, 1.0)).xy;
    if (max(abs(onMap.x), abs(onMap.y)) >= 0.95) {
        // Where the lighting fades the cover out to none (deferred_shading.fs).
        discard;
    }
    ivec2 texels[4];
    float around[4];
    float near[4];
    sfeSkyCoverAround(pixel, texels, around, near);
    if (max(max(around[0], around[1]), max(around[2], around[3])) >= kSfeSkyCoverOwnWalk) {
        discard;
    }
    gl_FragDepth = 0.0;
    Own = vec4(-1.0);
}
