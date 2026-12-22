#ifndef SFE_DOF_BLOCK_GLSL
#define SFE_DOF_BLOCK_GLSL
#include "sfe_shared.glsl"
// What the depth of field (dof.fs, DoFPass) is given.
// Shared with C++: renderModule/renderPasses/DoFPass.h is its home (renderModule/GpuShared.h).

struct SfeDofBlock {
    vec3 viewPos;
    float focusDistance SFE_INIT(18.f);
    float focusRange SFE_INIT(28.f);
    float maxBlur SFE_INIT(3.5f);
    vec2 resolution SFE_INIT(vec2(1.f));
};

#endif
