#ifndef SFE_CASCADE_PUSH_GLSL
#define SFE_CASCADE_PUSH_GLSL
// What CascadedShadowPass pushes for each cascade's casters: one block for every stage of its programs, as OpenGL links
// a program only where the stages that declare a block declare it alike. Included after sfe.glsl.
SFE_PUSH_BLOCK PushConstants {
    int cascadeLayer;
    float leafLight; // the share of the sun a tree's or a plant's leaves let through (cascadeShadowMap.fs)
    float nearOnly;  // 1: the cascade holds only what stands near it (CsmFrame::firstWhole; cascadeShadowMap_csm.vs)
} params;
#endif
