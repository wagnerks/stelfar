#ifndef SFE_TAA_BLOCK_GLSL
#define SFE_TAA_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the temporal resolve (taa.fs) and the upscaler's inputs (upscale_inputs.fs) are given (TAAPass).
// Shared with C++: renderModule/renderPasses/TAAPass.h is its home (renderModule/GpuShared.h).

struct SfeTaaBlock {
    mat4 prevPV SFE_INIT(mat4(1.f));
    mat4 curPV SFE_INIT(mat4(1.f));
    vec2 resolution SFE_INIT(vec2(1.f));
    float blend SFE_INIT(0.92f);
    int reset SFE_INIT(1);
    mat4 skyBefore SFE_INIT(mat4(1.f)); // from this frame's far plane to last frame's screen, by the camera's turn alone (TAAPass.cpp)
    vec4 jitter;    // xy: this frame's jitter in the render's pixels (a point at uv u drawn at u + jitter / its size)
};

#endif
