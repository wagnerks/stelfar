#version 450 core
#include "sfe.glsl"
// The walk's next dispatches and its draw from what the pass before counted, one invocation: mode 0 after the cells (a
// workgroup a cell reached), 2 after the bricks (the step after the copies writes its own: scene_bins.cs) (the voxels' draw, 18 vertices a brick: its three faces towards the eye; the impostors',
// 6 a copy: its card; each list's two draws, those of copies with words from their part of the list on).
layout(local_size_x = 1) in;
#include "sfe_scene_walk.glsl"

void main() {
    if (step.mode == 0u) {
        counters.copiesArgs[0] = counters.reached;
        counters.copiesArgs[1] = 1u;
        counters.copiesArgs[2] = 1u;
    }
    else {
        counters.drawArgs[0] = min(counters.bricks, walk.brickCapacity) * 18u;
        counters.drawArgs[1] = 1u;
        counters.drawArgs[2] = 0u;
        counters.drawArgs[3] = 0u;
        counters.impostorArgs[0] = min(counters.impostors, walk.impostorCapacity) * 6u;
        counters.impostorArgs[1] = 1u;
        counters.impostorArgs[2] = 0u;
        counters.impostorArgs[3] = 0u;
        counters.drawWordedArgs[0] = min(counters.bricksWorded, walk.brickWordedCapacity) * 18u;
        counters.drawWordedArgs[1] = 1u;
        counters.drawWordedArgs[2] = walk.brickCapacity * 18u;
        counters.drawWordedArgs[3] = 0u;
        counters.impostorWordedArgs[0] = min(counters.impostorsWorded, walk.impostorWordedCapacity) * 6u;
        counters.impostorWordedArgs[1] = 1u;
        counters.impostorWordedArgs[2] = walk.impostorCapacity * 6u;
        counters.impostorWordedArgs[3] = 0u;
    }
}
