#version 450 core
#include "sfe.glsl"
// What the device's own upscaler takes beside the picture (TAAPass::resolveByDriver), on the resolve's set and constants
// (taa.fs's): as it is (or SFE_UPSCALE_MOTION) each render pixel's motion, SFE_UPSCALE_DEPTH the depth at the picture's
// size.
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 2)) uniform sampler2D sceneDepth; // 1 where nothing was drawn
layout(SFE_SET(0, 3)) uniform sampler2D velocity;   // the g-buffer's: a point's uv now less its uv the frame before
layout(SFE_SET(0, 4)) uniform sampler2D gbufferDepth;

layout(SFE_SET(0, 15), std140) uniform PushConstants {
    mat4 prevPV;
    mat4 curPV;
    vec2 resolution; // the render's size
    float blend;
    int reset;
    mat4 skyBefore;  // from this frame's far plane to last frame's screen, by the camera's turn alone (TAAPass.cpp)
    vec4 jitter;     // xy: this frame's jitter in the render's pixels (a point at uv u drawn at u + jitter / its size)
} params;

#ifndef SFE_UPSCALE_DEPTH
layout(location = 0) out vec2 Motion;

// Where what the pixel shows was the frame before less where it is, in render pixels: a surface's by the g-buffer's motion,
// the sky's -- which the g-buffer has none for -- by the camera's turn, as the own resolve takes its history (taa.fs).
void main() {
    ivec2 at = ivec2(TexCoords * params.resolution);
    vec2 before = TexCoords;
    if (texelFetch(sceneDepth, at, 0).r < 1.0) {
        before = TexCoords - texelFetch(velocity, at, 0).xy;
    }
    else {
        vec4 was = params.skyBefore * vec4(TexCoords * 2.0 - 1.0, 1.0, 1.0);
        if (was.w > 1e-6) {
            before = was.xy / was.w * 0.5 + 0.5;
        }
    }
    Motion = (before - TexCoords) * params.resolution;
}
#endif

#ifdef SFE_UPSCALE_DEPTH
// Each pixel of the picture the depth of the render pixel it is drawn from: where the point seen there was drawn in the
// jittered render, as the own resolve's drawing up has it (taa.fs, resolveUp).
void main() {
    vec2 at = TexCoords * params.resolution + params.jitter.xy - 0.5;
    ivec2 most = ivec2(params.resolution) - 1;
    gl_FragDepth = texelFetch(gbufferDepth, clamp(ivec2(floor(at + 0.5)), ivec2(0), most), 0).r;
}
#endif
