#ifndef SFE_CASCADE_PUSH_GLSL
#define SFE_CASCADE_PUSH_GLSL
#include "sfe_shared.glsl"
// Shared with C++: renderModule/renderPasses/CascadedShadowPass.cpp and SkyCoverPass.cpp are its homes (renderModule/GpuShared.h).

// What CascadedShadowPass pushes for each cascade's casters: one block for every stage of its programs, as OpenGL links
// a program only where the stages that declare a block declare it alike. Included after sfe.glsl. SkyCoverPass pushes
// its casters the same.
struct SfeCascadePush {
    int cascadeLayer;
    float leafLight; // the share of the sun a tree's or a plant's leaves let through (cascadeShadowMap.fs)
    float nearOnly;  // 1: the cascade holds only what stands near it (CsmFrame::firstWhole; cascadeShadowMap_csm.vs)
    float pad;
};

#ifndef SFE_SHARED_TYPES
SFE_PUSH_BLOCK PushConstants {
    SfeCascadePush params;
};
#endif
#endif
