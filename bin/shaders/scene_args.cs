#version 450 core
#include "sfe.glsl"
// The walk's next dispatches and its draw from what the pass before counted, one invocation: mode 0 after the cells (a
// workgroup a cell reached), 1 after the copies (64 parts a workgroup to give their slots, a workgroup a voxel item for
// its bricks), 2 after the bricks (the voxels' draw, 18 vertices a brick: its three faces towards the eye).
layout(local_size_x = 1) in;
#include "sfe_scene_walk.glsl"

void main() {
    if (step.mode == 0u) {
        counters.copiesArgs[0] = counters.reached;
        counters.copiesArgs[1] = 1u;
        counters.copiesArgs[2] = 1u;
    }
    else if (step.mode == 1u) {
        uint pending = min(counters.pending, walk.pendingCapacity);
        counters.scatterArgs[0] = (pending + 63u) / 64u;
        counters.scatterArgs[1] = 1u;
        counters.scatterArgs[2] = 1u;
        counters.bricksArgs[0] = min(counters.voxelItems, walk.itemCapacity);
        counters.bricksArgs[1] = 1u;
        counters.bricksArgs[2] = 1u;
    }
    else {
        counters.drawArgs[0] = min(counters.bricks, walk.brickCapacity) * 18u;
        counters.drawArgs[1] = 1u;
        counters.drawArgs[2] = 0u;
        counters.drawArgs[3] = 0u;
    }
}
