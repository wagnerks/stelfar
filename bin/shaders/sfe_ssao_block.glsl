#ifndef SFE_SSAO_BLOCK_GLSL
#define SFE_SSAO_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the ambient occlusion (ssao.fs, SSAOPass) is given.
// Shared with C++: renderModule/renderPasses/SSAOPass.h is its home (renderModule/GpuShared.h).

struct SfeSsaoBlock {
    float power SFE_INIT(1.5f);      // the visibility raised to it
    float foliageFloor SFE_INIT(0.85f); // the least a leaf or a blade keeps, and fur and hair (kSfeShadeFur, kSfeShadeHair)
    float radius SFE_INIT(1.5f);    // metres round a point searched for what covers it
    float thickness SFE_INIT(0.5f); // metres what stands in front of a point is taken to go back from its face
    float frameIndex;
    float pad0;
    float pad1;
    float pad2;
};

#endif
