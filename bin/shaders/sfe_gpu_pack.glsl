#ifndef SFE_GPU_PACK_GLSL
#define SFE_GPU_PACK_GLSL
#include "sfe_shared.glsl"
// What gpu_pack_count.cs and gpu_pack.cs share: the commands the cull wrote, one per batch, and the draw groups cut into
// stretches of 256 commands, one workgroup a stretch. A group's commands with instances go to the start of its range in
// their order (the G-buffer's nearest first stays so), each stretch's after the ones the group's stretches before it
// keep, so every stretch of every group packs at once: one workgroup a group walked a group of thousands of batches
// alone, a tenth of a millisecond for the G-buffer's. The commands' stretch and the groups' head are GpuScene's too
// (GpuScene.cpp, their C++ home).
const uint kSfePackStretch = 256u;

// This phase's commands start commandOffset into Culled and the packed Commands, its counts countOffset into Counts, and
// its stretches' sums sumOffset into Sums.
struct SfePackHead {
    uint groupCount;
    uint commandOffset;
    uint countOffset;
    uint stretchCount;
    uint sumOffset;
    uint pad0;
    uint pad1;
    uint pad2;
};

#ifndef SFE_SHARED_TYPES
#include "sfe_scene.glsl"

// Per batch, as the cull wrote it (gpu_cull.cs); this phase's commandOffset in.
layout(SFE_SET(0, 30), std430) readonly buffer Culled {
    SfeDrawCommand culled[];
};

// The head, then per group its first batch, how many, and its first stretch (a group with no batches has one, so its count
// is written).
layout(SFE_SET(0, 35), std430) readonly buffer Groups {
    SfePackHead groups;
    uvec4 groupRanges[];
};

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
        if (groupRanges[mid].z <= stretch) {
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
    uint next = group + 1u < groups.groupCount ? groupRanges[group + 1u].z : groups.stretchCount;
    return uvec2(groupRanges[group].z, next - groupRanges[group].z);
}

#endif
#endif
