#version 450 core
#include "sfe.glsl"
// The bricks of the view's voxel items (scene_nodes.cs's cells, scene_copies.cs's copies), a workgroup an item: each brick's
// occupied box, grown by what wind may move it, in the view and -- the occlusion's second phase -- not behind the depth
// pyramid, listed for the voxels' draw (voxel.vs): in the list's first part those of copies with no words of their own, in
// its second those of copies with (sfe_scene_tree.glsl's TreeBricks).
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint it = gl_WorkGroupID.x;
    if (it >= min(counters.voxelItems, walk.itemCapacity)) {
        return;
    }
    uvec4 item = sfeTreeVoxelItems[it];
    bool cell = item.x == kSfeTreeItemCell;
    uint first;
    uint count;
    float edge;
    vec3 origin;
    mat4 m = mat4(1.0);
    bool worded;
    if (cell) {
        SfeTreeCell c = sfeTreeCells[item.y];
        worded = (c.flags & kSfeTreeCellWorded) != 0u;
        first = c.firstBrick;
        count = (c.flags & kSfeTreeCellHeld) != 0u ? c.brickCount : 0u;
        edge = c.edge;
        origin = c.origin.xyz;
    }
    else {
        SfeTreeLevel level = sfeTreeLevels[item.z];
        first = level.firstBrick;
        count = level.brickCount;
        edge = level.edge;
        origin = level.origin;
        m = model[item.y];
        worded = sfeTreeWorded(item.y);
    }
    for (uint i = gl_LocalInvocationID.x; i < count; i += 64u) {
        uint index = first + i;
        SfeTreeBrick brick = cell ? sfeTreeCellBrick(index) : sfeTreeModelBrick(index);
        uint box = sfeTreeBoxOf(brick.occupied);
        vec3 lo;
        vec3 hi;
        sfeTreeBoxBounds(brick, box, lo, hi);
        vec3 localCenter = origin + (lo + hi) * 0.5 * edge;
        vec3 localExtents = (hi - lo) * 0.5 * edge;
        vec3 center = (m * vec4(localCenter, 1.0)).xyz;
        vec3 extents = abs(m[0].xyz) * localExtents.x + abs(m[1].xyz) * localExtents.y + abs(m[2].xyz) * localExtents.z + vec3(kSfeTreeSwayReach);
        if (!sfeViewBoxSeen(center, extents)) {
            continue;
        }
        if (view.occlusion == 2u && sfeViewOccluded(view.viewProj, center, extents)) {
            continue;
        }
        uvec4 entry = uvec4(it, index, box, walk.show);
        if (worded) {
            uint at = atomicAdd(counters.bricksWorded, 1u);
            if (at < walk.brickWordedCapacity) {
                sfeTreeBricks[walk.brickCapacity + at] = entry;
            }
        }
        else {
            uint at = atomicAdd(counters.bricks, 1u);
            if (at < walk.brickCapacity) {
                sfeTreeBricks[at] = entry;
            }
        }
    }
}
