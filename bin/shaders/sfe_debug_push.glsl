#ifndef SFE_DEBUG_PUSH_GLSL
#define SFE_DEBUG_PUSH_GLSL
#include "sfe_shared.glsl"
// What DebugPass pushes its draws: the triangles' (simpleColoredTriangle.vs, .fs) and the lines' (xyzLines.vs,
// colored_lines.fs).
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
