#version 450 core
#include "sfe.glsl"
// After gpu_pack_count.cs: one workgroup per stretch of a draw group's commands writes the ones with instances into
// Commands, after what the group's stretches before it keep, in their order, and the group's last stretch writes how many
// the group keeps to its count, which the draw takes its count from (sfe_gpu_pack.glsl). Every batch of every level of
// every mesh has a command, most with nothing in them, and an empty command sent to the GPU costs about what a small draw
// does: tens of thousands of them a frame.
layout(local_size_x = 256) in;

#include "sfe_gpu_pack.glsl"

layout(SFE_SET(0, 36), std430) writeonly buffer Commands {
    SfeDrawCommand commands[];
};
layout(SFE_SET(0, 34), std430) writeonly buffer Counts {
    uint counts[];
};

shared uint before;
shared uint ranks[kSfePackStretch];

void main() {
    uint stretch = gl_WorkGroupID.x;
    uint t = gl_LocalInvocationID.x;
    uint g = sfePackGroup(stretch);
    uvec4 range = groupRanges[g];
    uvec2 stretches = sfePackStretches(g);
    uint k = stretch - stretches.x;
    if (t == 0u) {
        before = 0u;
    }
    barrier();
    // What the group's stretches before this one keep: one sum a thread.
    uint mine = 0u;
    for (uint j = t; j < k; j += kSfePackStretch) {
        mine += sums[groups.sumOffset + stretches.x + j];
    }
    if (mine > 0u) {
        atomicAdd(before, mine);
    }

    uint i = k * kSfePackStretch + t;
    SfeDrawCommand command = SfeDrawCommand(0u, 0u, 0u, 0, 0u);
    bool live = false;
    if (i < range.y) {
        command = culled[groups.commandOffset + range.x + i];
        live = command.instanceCount > 0u;
    }
    // Each one's place among the live ones of this stretch.
    ranks[t] = live ? 1u : 0u;
    barrier();
    for (uint step = 1u; step < kSfePackStretch; step <<= 1u) {
        uint add = t >= step ? ranks[t - step] : 0u;
        barrier();
        ranks[t] += add;
        barrier();
    }
    if (live) {
        commands[groups.commandOffset + range.x + before + ranks[t] - 1u] = command;
    }
    if (t == 0u && k + 1u == stretches.y) {
        counts[groups.countOffset + g] = before + ranks[kSfePackStretch - 1u];
    }
}
