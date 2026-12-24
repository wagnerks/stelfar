#ifndef SFE_SSR_BLOCK_GLSL
#define SFE_SSR_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the screen-space reflections (ssr.fs, SSRPass) are given.
// Shared with C++: renderModule/renderPasses/SSRPass.h is its home (renderModule/GpuShared.h).

struct SfeSsrBlock {
    vec3 viewPos;
    float maxDistance SFE_INIT(12.f);
    vec2 resolution SFE_INIT(vec2(1.f));
    float faintest SFE_INIT(0.018f); // what mirrors less than this share of the light is not marched
    float stride SFE_INIT(2.f); // the picture's pixels, each way, a texel of the march stands for
};

#endif
