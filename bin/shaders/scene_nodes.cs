#version 450 core
#include "sfe.glsl"
// The tree's cells for one view, an invocation a cell slot: the walk down from the roots (SceneAggregates::walk) worked out
// for each cell from its own way up. A cell is reached when every cell on its way down is walked into and none over it
// stands in; reached, it stands in itself -- a voxel item, and a cell drawn -- or its copies are tried (scene_copies.cs).
// Wanted made is the first cell on a way down that would stand in had it its aggregate.
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint n = gl_GlobalInvocationID.x;
    if (n >= walk.nodeCount) {
        return;
    }
    SfeTreeNode node = sfeTreeNodes[n];
    if (node.level == kSfeTreeNone || !sfeTreeCellTaken(node)) {
        return;
    }
    // Up to the root: every cell over it walked into and none standing in; one wanted makes everything under it wanted
    // already. At most as many as the tree has levels; the guard only against a slot read while it was changed.
    bool wantedOver = false;
    uint up = node.parent;
    for (uint guard = 0u; up != kSfeTreeNone && guard < 64u; ++guard) {
        SfeTreeNode above = sfeTreeNodes[up];
        if (above.level == kSfeTreeNone || !sfeTreeCellTaken(above)) {
            return;
        }
        float depth = sfeTreeDepth(above.lo, above.hi);
        if (sfeTreeStands(up, above, depth)) {
            return;
        }
        wantedOver = wantedOver || sfeTreeWants(up, above, depth);
        up = above.parent;
    }
    float depth = sfeTreeDepth(node.lo, node.hi);
    if (sfeTreeStands(n, node, depth)) {
        uint at = atomicAdd(counters.voxelItems, 1u);
        if (at < walk.itemCapacity) {
            sfeTreeVoxelItems[at] = uvec4(kSfeTreeItemCell, n, 0u, 0u);
        }
        uint drawnAt = atomicAdd(feedback.drawn, 1u);
        if (drawnAt < feedback.capacity) {
            feedback.entries[drawnAt] = n;
        }
        return;
    }
    if (!wantedOver && sfeTreeWants(n, node, depth)) {
        uint wantedAt = atomicAdd(feedback.wanted, 1u);
        if (wantedAt < feedback.capacity) {
            feedback.entries[feedback.capacity + 2u * wantedAt] = n;
            feedback.entries[feedback.capacity + 2u * wantedAt + 1u] = floatBitsToUint(depth);
        }
    }
    if (node.itemCount > 0u) {
        // Never more than the cells: the list has room for every slot. Counted straight into the copies' dispatch.
        sfeTreeReached[atomicAdd(counters.copiesArgs[0], 1u)] = n;
    }
}
