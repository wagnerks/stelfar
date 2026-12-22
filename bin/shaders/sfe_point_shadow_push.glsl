#ifndef SFE_POINT_SHADOW_PUSH_GLSL
#define SFE_POINT_SHADOW_PUSH_GLSL
#include "sfe_shared.glsl"
// What a point light's shadow draws are pushed (PointLightPass): the face drawn, its layer of the cube maps' array.
// Shared with C++: renderModule/renderPasses/PointLightPass.cpp is its home (renderModule/GpuShared.h).

struct SfePointShadowPush {
    int face;
    int pad0;
    int pad1;
    int pad2;
};

#endif
