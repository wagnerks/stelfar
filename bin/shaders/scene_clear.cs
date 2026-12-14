#version 450 core
#include "sfe.glsl"
// The walk's counters and its bins emptied (sfe_scene_walk.glsl): mode 0 at a view's start, everything; mode 1 at the start
// of its second phase, what that phase counts again -- its copies' parts and bins, its bricks -- leaving the cells reached,
// the voxel items, the impostors and the slots given out to the first phase. The frame's first walk empties the feedback
// too, its shapes' words with it (one an invocation, as many as walk.shapeCount: SceneCopies dispatches enough of them).
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint i = gl_GlobalInvocationID.x;
    if (i < walk.binCount * 2u) {
        sfeTreeBinCounts[i] = 0u;
    }
    if (step.first != 0u && i < walk.shapeCount) {
        feedback.entries[3u * step.capacity + i] = 0xFFFFFFFFu;
        for (uint count = 0u; count < kSfeImpostorCounts; ++count) {
            feedback.entries[3u * step.capacity + walk.shapeCount + i * kSfeImpostorCounts + count] = 0u;
        }
    }
    if (i == 0u) {
        if (step.mode == 0u) {
            // The copies' dispatch, a workgroup a cell the cells' step reaches (scene_nodes.cs counts them into it).
            counters.copiesArgs[0] = 0u;
            counters.copiesArgs[1] = 1u;
            counters.copiesArgs[2] = 1u;
            counters.copiesArgs[3] = 0u;
            counters.voxelItems = 0u;
            counters.copies = 0u;
            counters.impostors = 0u;
            counters.impostorsWorded = 0u;
        }
        counters.pending = 0u;
        counters.bricks = 0u;
        counters.bricksWorded = 0u;
        counters.drawWordedArgs[0] = 0u;
        counters.drawWordedArgs[1] = 1u;
        counters.drawWordedArgs[2] = 0u;
        counters.drawWordedArgs[3] = 0u;
        counters.impostorWordedArgs[0] = 0u;
        counters.impostorWordedArgs[1] = 1u;
        counters.impostorWordedArgs[2] = 0u;
        counters.impostorWordedArgs[3] = 0u;
        counters.drawArgs[0] = 0u;
        counters.drawArgs[1] = 1u;
        counters.drawArgs[2] = 0u;
        counters.drawArgs[3] = 0u;
        counters.impostorArgs[0] = 0u;
        counters.impostorArgs[1] = 1u;
        counters.impostorArgs[2] = 0u;
        counters.impostorArgs[3] = 0u;
        if (step.first != 0u) {
            feedback.drawn = 0u;
            feedback.wanted = 0u;
            feedback.capacity = step.capacity;
        }
    }
}
