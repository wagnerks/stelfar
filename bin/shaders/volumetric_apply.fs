#version 450 core
#include "sfe.glsl"
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 1)) uniform sampler2D volumeLight;
layout(SFE_SET(0, 2)) uniform sampler2D sceneDepth;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

// The march's own (volumetric.fs).
layout(SFE_SET(0, 15), std140) uniform PushConstants {
    vec3 viewPos;
    float density;
    vec3 lightDir;
    float anisotropy;
    vec3 lightColor;
    float intensity;
    vec2 resolution;
    int cascadeCount;
    float maxDistance;
    float cloudCoverage;
} params;

// The light in the haze is marched once for every 4x4 pixels of a screen 1080 lines high (volumetric.fs), its 4x4 blocks
// put back together (volumetric_blur.fs), and brought back to each pixel from the two by two texels round it, each by
// how near it is (bilinear) and only as far as its ray ends about where this pixel's does: by the filter weights alone
// the haze far behind a trunk lay over its edge in a bright rim, and the trunk's clear air over the haze beside it.
void main() {
    // This pixel's ray, as the march takes one: to what the pixel shows, no further than maxDistance, and that far into
    // the sky.
    vec3 surface = sfeScenePosition(sceneDepth, TexCoords, matrices.invProjection, matrices.invView);
    float rayLen = dot(surface, surface) > 1e-4 ? min(length(surface - params.viewPos), params.maxDistance) : params.maxDistance;

    ivec2 size = textureSize(volumeLight, 0);
    vec2 t = TexCoords * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(t));
    vec2 f = t - vec2(base);

    // A tenth of the ray apart is the same surface: the ground far off, seen at a slant, is up to that much further at
    // the next texel up the screen, and haze along a ray that much longer or shorter looks no different. The texel whose
    // ray ends nearest to this one's is all there is where none is that near: a twig thinner than a texel.
    float tolerance = 0.1 * rayLen + 0.1;
    vec2 sum = vec2(0.0);
    float wsum = 0.0;
    vec2 nearest = vec2(0.0, 1.0);
    float nearestOff = 1e30;
    for (int y = 0; y <= 1; ++y) {
        float wy = y == 0 ? 1.0 - f.y : f.y;
        for (int x = 0; x <= 1; ++x) {
            vec3 texel = texelFetch(volumeLight, clamp(base + ivec2(x, y), ivec2(0), size - 1), 0).rgb;
            float off = abs(texel.b - rayLen) / tolerance;
            float w = wy * (x == 0 ? 1.0 - f.x : f.x) * exp(-off * off);
            sum += texel.rg * w;
            wsum += w;
            if (off < nearestOff) {
                nearestOff = off;
                nearest = texel.rg;
            }
        }
    }
    vec2 v = wsum > 1e-4 ? sum / wsum : nearest;
    // Over the picture (VolumetricPass, blended): the light the haze adds and, in alpha, how much of what is behind it
    // gets through.
    FragColor = vec4(params.lightColor * v.x, v.y);
}
