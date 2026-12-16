#ifndef SFE_SSS_BLOCK_GLSL
#define SFE_SSS_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the scatter under the skin (sss.fs, SSSPass) is given.
// Shared with C++: renderModule/renderPasses/SSSPass.h is its home (renderModule/GpuShared.h).

struct SfeSssBlock {
    float strength SFE_INIT(1.f);
    float radius SFE_INIT(5.f);
    vec2 resolution SFE_INIT(vec2(1.f));
};

#endif
