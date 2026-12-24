#version 450 core
#include "sfe.glsl"
layout(location = 0) out vec4 FragColor;

// The reflections marched at half size (ssr.fs): a texel the reflection times how much of it shows and, in alpha, the
// share of the picture it stands in for, for the full-size pixel at `stride` times its place (SSRPass: two up to 2160 lines, four from there);
// nothing where nothing is reflected.
layout(SFE_SET(0, 0)) uniform sampler2D reflections;
layout(SFE_SET(0, 1)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 2)) uniform sampler2D gAlbedoSpec;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

// The view distance of what is drawn at a full-size pixel, negative where nothing is.
float viewZ(ivec2 pixel) {
    float depth = texelFetch(sceneDepth, pixel, 0).r;
    if (depth >= 1.0) {
        return -1.0;
    }
    return matrices.projection[3][2] / ((depth * 2.0 - 1.0) + matrices.projection[2][2]);
}

// Laid over the picture (SSRPass, blended: the picture times one less the alpha, plus the colour), each pixel from the
// two by two texels round it, by how near the pixels they were marched for lie to it and how near their depth is to
// its own: a reflection on wet ground stops at the edge of a wheel standing in it, and the wheel's own stops there too.
// Where none lies on its surface (a twig a pixel thin), the one nearest it in depth. Not on a pixel too rough to be
// marched (ssr.fs), whatever its neighbours reflect.
void main() {
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    if (texelFetch(gAlbedoSpec, pixel, 0).a > 0.72) {
        discard;
    }
    const float z = viewZ(pixel);
    if (z < 0.0) {
        discard;
    }
    const ivec2 size = textureSize(reflections, 0);
    const ivec2 full = textureSize(sceneDepth, 0);
    const int stride = max(1, full.y / size.y);
    const ivec2 base = pixel / stride;
    const vec2 f = vec2(pixel - base * stride) / float(stride);
    // A twentieth of the distance and five centimetres apart is the same surface: the ground at a slant is less than a
    // hundredth further a pixel on.
    const float tolerance = 0.05 * z + 0.05;
    vec4 sum = vec4(0.0);
    float weights = 0.0;
    vec4 nearest = vec4(0.0);
    float nearestOff = 1e30;
    for (int j = 0; j < 2; ++j) {
        for (int i = 0; i < 2; ++i) {
            const float w = (i == 0 ? 1.0 - f.x : f.x) * (j == 0 ? 1.0 - f.y : f.y);
            if (w <= 0.0) {
                continue;
            }
            const ivec2 t = min(base + ivec2(i, j), size - 1);
            const float zt = viewZ(min(t * stride, full - 1));
            if (zt < 0.0) {
                continue;
            }
            const vec4 texel = texelFetch(reflections, t, 0);
            const float off = abs(zt - z) / tolerance;
            const float weight = w * exp(-off * off);
            sum += texel * weight;
            weights += weight;
            if (off < nearestOff) {
                nearestOff = off;
                nearest = texel;
            }
        }
    }
    const vec4 reflection = weights > 1e-4 ? sum / weights : nearest;
    if (max(reflection.a, max(reflection.r, max(reflection.g, reflection.b))) <= 0.0) {
        discard;
    }
    FragColor = reflection;
}
