#version 450 core
#include "sfe.glsl"
// The share of the sky's light left by what stands over the scene (sfe_sky_cover.glsl) at the pixels sky_cover_mark.fs
// marked, each walking its own rays and weighing them by its own facing, as the lighting once did at every pixel. Shaded
// only where the mark passed the depth test (tested before the shader, never written), so the few marked pixels make
// whole groups of their own instead of each holding up the 31 unmarked round it.
layout(early_fragment_tests) in;
layout(location = 0) out vec4 Own;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2DShadow skyCoverMap;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

SFE_PUSH_BLOCK PushConstants {
    mat4 matrix; // world to the map
    vec4 cover;  // x the lift
} pc;

#define SFE_SKY_COVER_MATRIX pc.matrix
#include "sfe_sky_cover_map.glsl"

void main() {
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const vec3 Normal = normalize(texelFetch(gNormal, pixel, 0).rgb);
    const vec3 at = sfeScenePosition(sceneDepth, (vec2(pixel) + 0.5) / vec2(textureSize(sceneDepth, 0)), matrices.invProjection, matrices.invView);
    // Asked a little off the surface, as SkyCoverRaysPass asks, so a leaf is not its own cover.
    const vec3 from = at + Normal * 0.1;
    Own = vec4(sfeSkyCoverOpen(from.x, from.y, from.z, Normal.x, Normal.y, Normal.z, pc.cover.x), 0.0, 0.0, 1.0);
}
