#version 450 core
#include "sfe.glsl"
// Each bin's copies given their slots in the view's region, an invocation a bin, and its command written: its batch's in the
// view's culled commands (the second phase's after the first's), which gpu_pack.cs packs with the rest of its group's. A
// bin with no copies is left as it is: the flat cull, before the walk in every view and phase, wrote its command empty
// (gpu_cull.cs), and its counts are the clear's 0s, which nothing reads with no copies in it. The first invocation also writes the next
// step's dispatches from what the copies counted: 64 parts a workgroup to give their slots, a workgroup a voxel item for its
// bricks (one is dispatched with no bins at all).
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint b = gl_GlobalInvocationID.x;
    if (b == 0u) {
        uint pending = min(counters.pending, walk.pendingCapacity);
        counters.scatterArgs[0] = (pending + 63u) / 64u;
        counters.scatterArgs[1] = 1u;
        counters.scatterArgs[2] = 1u;
        counters.bricksArgs[0] = min(counters.voxelItems, walk.itemCapacity);
        counters.bricksArgs[1] = 1u;
        counters.bricksArgs[2] = 1u;
    }
    if (b >= walk.binCount) {
        return;
    }
    uint count = sfeTreeBinCounts[2u * b];
    if (count == 0u) {
        return;
    }
    uint base = atomicAdd(counters.copies, count);
    // Past the region's room: as many as it holds (the slots asked for counted all the same).
    uint room = walk.regionCapacity > base ? walk.regionCapacity - base : 0u;
    count = min(count, room);
    sfeTreeBinCounts[2u * b] = count;
    sfeTreeBinCounts[2u * b + 1u] = base;
    SfeTreeBin bin = sfeTreeBins[b];
    GpuMesh mesh = meshes[bin.mesh];
    uint at = (view.occlusion == 2u ? view.batchCount : 0u) + bin.batch;
    commands[at] = SfeDrawCommand(mesh.indexCount, count, mesh.firstIndex, int(mesh.firstVertex), walk.region + base);
}
