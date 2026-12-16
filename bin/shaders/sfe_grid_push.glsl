#ifndef SFE_GRID_PUSH_GLSL
#define SFE_GRID_PUSH_GLSL
#include "sfe_shared.glsl"
// What the editor's grid (grid.vs, grid.fs; GeometryPass) is pushed.
// Shared with C++: renderModule/renderPasses/GeometryPass.h is its home (renderModule/GpuShared.h).

struct SfeGridPush {
    vec4 cameraPos;
    float farPlane;
    float nearPlane;
    float pad0;
    float pad1;
};

#endif
