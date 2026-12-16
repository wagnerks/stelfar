#ifndef SFE_FUR_SHELL_GLSL
#define SFE_FUR_SHELL_GLSL
#include "sfe_shared.glsl"
// What a fur shell's draw is pushed (sfe_gbuffer_vertex.glsl, GeometryPass): the shell drawn and how many there are.
// Shared with C++: renderModule/renderPasses/GeometryPass.cpp is its home (renderModule/GpuShared.h).

struct SfeFurShell {
    uint shell;
    uint shells;
    uint pad0;
    uint pad1;
};

#endif
