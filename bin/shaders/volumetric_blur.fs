#version 450 core
#include "sfe.glsl"
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 1)) uniform sampler2D volumeLight;

// The march's 4x4 blocks put back together (VolumetricPass): volumetric.fs starts each texel's ray its own sixteenth of a
// step in (sfeBlockNoise), and each texel here takes the block round it, half weight on the outer ring so that every
// sixteenth counts once (block_blur.cs's kernel), only from texels whose rays end about where its own does: by the
// kernel alone the haze far behind a trunk lay over its edge in a bright rim, and the trunk's clear air over the haze
// beside it. Its own ray's length kept, for volumetric_apply.fs to bring it to each pixel by.
// Once a texel here and four reads a pixel there, against the 36 a pixel the apply took, each pixel's own (0.24 ms at 4K).
void main() {
    const ivec2 size = textureSize(volumeLight, 0);
    const ivec2 t = ivec2(gl_FragCoord.xy);
    const vec3 centre = texelFetch(volumeLight, t, 0).rgb;
    // A tenth of the ray apart is the same surface: the ground far off, seen at a slant, is up to that much further at
    // the next texel up the screen, and haze along a ray that much longer or shorter looks no different.
    const float tolerance = 0.1 * centre.b + 0.1;
    vec2 sum = vec2(0.0);
    float wsum = 0.0;
    for (int y = -2; y <= 2; ++y) {
        for (int x = -2; x <= 2; ++x) {
            const vec3 texel = texelFetch(volumeLight, clamp(t + ivec2(x, y), ivec2(0), size - 1), 0).rgb;
            const float off = abs(texel.b - centre.b) / tolerance;
            const float w = (abs(x) == 2 ? 0.5 : 1.0) * (abs(y) == 2 ? 0.5 : 1.0) * exp(-off * off);
            sum += texel.rg * w;
            wsum += w;
        }
    }
    // The centre's own weight is one: never nothing.
    FragColor = vec4(sum / wsum, centre.b, 0.0);
}
