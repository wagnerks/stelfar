#version 450 core
#include "sfe.glsl"
// After gpu_cull.cs, before gpu_pack.cs: one workgroup per stretch of a draw group's commands counts the ones with
// instances (sfe_gpu_pack.glsl).
layout(local_size_x = 256) in;

#include "sfe_gpu_pack.glsl"

shared uint live;

void main() {
    uint stretch = gl_WorkGroupID.x;
    uint t = gl_LocalInvocationID.x;
    uint g = sfePackGroup(stretch);
    uvec4 range = groups.ranges[g];
    uint i = (stretch - range.z) * SFE_PACK_STRETCH + t;
    if (t == 0u) {
        live = 0u;
    }
    barrier();
    if (i < range.y && culled[groups.commandOffset + range.x + i].instanceCount > 0u) {
        atomicAdd(live, 1u);
    }
    barrier();
    if (t == 0u) {
        sums[groups.sumOffset + stretch] = live;
    }
}
