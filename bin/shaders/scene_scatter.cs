#version 450 core
#include "sfe.glsl"
// Each copy's part put in its bin's slot (scene_bins.cs), an invocation a part: the instance the bin's command draws.
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i >= min(counters.pending, walk.pendingCapacity)) {
        return;
    }
    uvec4 part = sfeTreePending[i];
    if (part.y >= sfeTreeBinCounts[2u * part.x]) {
        return;
    }
    visible[walk.region + sfeTreeBinCounts[2u * part.x + 1u] + part.y] = VisibleInstance(part.z, part.w, 0u, 0u);
}
