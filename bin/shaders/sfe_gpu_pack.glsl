#ifndef SFE_GPU_PACK_GLSL
#define SFE_GPU_PACK_GLSL
// What gpu_pack_count.cs and gpu_pack.cs share: the commands the cull wrote, one per batch, and the draw groups cut into
// stretches of 256 commands, one workgroup a stretch. A group's commands with instances go to the start of its range in
// their order (the G-buffer's nearest first stays so), each stretch's after the ones the group's stretches before it
// keep, so every stretch of every group packs at once: one workgroup a group walked a group of thousands of batches
// alone, a tenth of a millisecond for the G-buffer's.
#define SFE_PACK_STRETCH 256u

struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

// Per batch, as the cull wrote it (gpu_cull.cs); this phase's commandOffset in.
layout(SFE_SET(0, 30), std430) readonly buffer Culled {
    DrawCommand culled[];
};

// ranges: per group its first batch, how many, and its first stretch (a group with no batches has one, so its count is
// written). This phase's commands start commandOffset into Culled and the packed Commands, its counts countOffset into
// Counts, and its stretches' sums sumOffset into Sums.
layout(SFE_SET(0, 35), std430) readonly buffer Groups {
    uint groupCount;
    uint commandOffset;
    uint countOffset;
    uint stretchCount;
    uint sumOffset;
    uint pad0;
    uint pad1;
    uint pad2;
    uvec4 ranges[];
} groups;

// Per stretch: how many of its commands have instances.
layout(SFE_SET(0, 37), std430) buffer Sums {
    uint sums[];
};

// The group a stretch is of: the last whose first stretch is not past it.
uint sfePackGroup(uint stretch) {
    uint lo = 0u;
    uint hi = groups.groupCount - 1u;
    while (lo < hi) {
        uint mid = (lo + hi + 1u) >> 1u;
        if (groups.ranges[mid].z <= stretch) {
            lo = mid;
        }
        else {
            hi = mid - 1u;
        }
    }
    return lo;
}

// The group's stretches, the first and how many.
uvec2 sfePackStretches(uint group) {
    uint next = group + 1u < groups.groupCount ? groups.ranges[group + 1u].z : groups.stretchCount;
    return uvec2(groups.ranges[group].z, next - groups.ranges[group].z);
}

#endif
