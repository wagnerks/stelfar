#ifndef SFE_DEBUG_PUSH_GLSL
#define SFE_DEBUG_PUSH_GLSL
#include "sfe_shared.glsl"
// What DebugPass pushes its draws: the triangles' (debug_triangles.vs, .fs) and the lines' (debug_lines.vs, .fs).
// Shared with C++: renderModule/renderPasses/DebugPass.h is its home (renderModule/GpuShared.h).

// The triangles: the eye, and projection times view.
struct SfeDebugTriangles {
    vec4 viewPos;
    mat4 PVM;
};

// The lines: their colour, and projection times view.
struct SfeDebugLines {
    vec4 color;
    mat4 PVM;
};

#endif
