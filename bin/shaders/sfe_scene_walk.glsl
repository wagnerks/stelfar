#ifndef SFE_SCENE_WALK_GLSL
#define SFE_SCENE_WALK_GLSL
// The walk of one view over the scene's tree (SceneCopies::cull), its passes in turn: scene_clear.cs, scene_nodes.cs,
// scene_args.cs, scene_copies.cs, scene_bins.cs, scene_scatter.cs, scene_bricks.cs. What they share: the tree, the view's
// cull (gpu_cull.cs's CullView, the same buffer), its walk's own numbers, and what each pass hands the next.
// Included after sfe.glsl.
#include "sfe_gpu_meshes.glsl"
#include "sfe_lod.glsl"
#include "sfe_scene_cull.glsl"
#include "sfe_cluster_lod.glsl"
#include "sfe_voxel.glsl"
#include "sfe_impostor.glsl"
#include "sfe_scene_tree.glsl"

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

layout(SFE_SET(0, 40), std430) readonly buffer TreeNodes {
    SfeTreeNode sfeTreeNodes[];
};
layout(SFE_SET(0, 41), std430) readonly buffer TreeItems {
    SfeTreeItem sfeTreeItems[];
};
// A list's bins (SceneCopies::BinRecord): the batch of its draw group whose command a bin's copies are drawn by, and the
// mesh of the level it draws.
struct SfeTreeBin {
    uint batch;
    uint mesh;
};
layout(SFE_SET(0, 46), std430) readonly buffer TreeBins {
    SfeTreeBin sfeTreeBins[];
};

// The view's cull, as gpu_cull.cs reads it.
layout(SFE_SET(0, 31), std430) readonly buffer CullView {
    uint mode;
    uint shapeCount;
    uint batchCount;
    uint lodBias;
    vec4 shapes[16];
    mat4 viewProj;
    uint occlusion;
    uint depthWidth;
    uint depthHeight;
    uint levels;
    uint levelOffsets[16];
    vec4 lodOrigin;
    float texelsPerMetre;
    float minTexels;
    uint patchHost;
    uint _patchPad;
    float groundLodDistance;
    float lodPixels;
    float lodLostPixels;
    float leastPixels;
    vec4 patchSquare;
    uint screenMeasured;
    uint screenWidth;
    uint screenHeight;
    uint screenPad;
} view;

layout(SFE_SET(0, 33), std430) readonly buffer Pyramid {
    float pyramid[];
};

// The walk's own numbers for the view (SceneCopies::WalkParams).
layout(SFE_SET(0, 51), std430) readonly buffer TreeWalk {
    vec4 eye;            // xyz where errors are measured from, w the pixels a unit shows as a unit deep (texels a unit, flat)
    vec4 forward;        // xyz the unit axis it looks along, w its near plane
    vec4 camera;         // xyz the player's camera, w the distance within which a copy takes the near fade's groups (0 none)
    uint perspective;    // 0: a shadow map's flat view
    float threshold;     // the pixels an error may show as
    uint viewMask;       // the kinds the view draws
    uint nodeCount;      // the tree's cell slots
    float finestEdge;    // the edge of the tree's finest cells
    float cellVoxels;    // a cell's edge in voxels
    uint voxels;         // 1: what shows within the threshold is drawn as voxels
    uint binCount;
    uint region;         // the first slot of the view's visible instances the copies are given
    uint regionCapacity;
    uint pendingCapacity;
    uint itemCapacity;   // voxel items
    uint brickCapacity;
    uint feedbackCapacity;
    uint nearBins;       // 1: the G-buffer's list, its bins with the near fade and without
    uint show;           // 1: its voxels drawn in flat colours by what they are (Params Geometry/showVoxels)
    uint impostors;      // 1: what shows within the threshold as its impostor is drawn so (Params Geometry/impostors)
    uint shapeCount;     // the shapes' impostor records, and their words in the feedback
    uint impostorCapacity;
    float copyPixels;    // the most pixels the largest copy under a cell may show as for the cell to stand in for it
    uint brickWordedCapacity;    // the bricks of copies with words, after brickCapacity of those without
    uint impostorWordedCapacity; // the impostors of copies with words, after impostorCapacity of those without
    float sharp;         // the pixels a texel of an impostor's frames may show as to be as sharp as the picture: one of its
                         // own, in the threshold's (a flat view: none)
    uint walkPad1;
} walk;

// The walk's counters, and the dispatches and the draw they make. Each list's counted past its capacity: what the view's
// lists are made as large as (SceneCopies reads them back).
layout(SFE_SET(0, 52), std430) buffer TreeCounters {
    uint pending;        // copies' parts given a bin
    uint voxelItems;
    uint bricks;
    uint copies;         // slots of the region given out, both phases
    uint impostors;      // copies drawn as their impostors, with no words of their own
    uint bricksWorded;   // bricks of copies with words
    uint impostorsWorded; // copies with words drawn as their impostors
    uint copiesArgs[4];  // a workgroup a cell whose copies are tried: the cells reached, counted as scene_nodes.cs reaches them
    uint scatterArgs[4]; // a workgroup 64 parts
    uint bricksArgs[4];  // a workgroup a voxel item
    uint drawArgs[4];    // the voxels' draw: vertex count, instance count, first vertex, first instance
    uint impostorArgs[4]; // the impostors' draw, the same
    uint drawWordedArgs[4];     // the voxels' of copies with words, from walk.brickCapacity's bricks
    uint impostorWordedArgs[4]; // the impostors' of copies with words, from walk.impostorCapacity's
} counters;

layout(SFE_SET(0, 53), std430) buffer TreeReached {
    uint sfeTreeReached[];
};
// A copy's part given a bin: x the bin, y its place among the bin's, z the copy's object, w its material.
layout(SFE_SET(0, 55), std430) buffer TreePending {
    uvec4 sfeTreePending[];
};
// Two words a bin: how many of its copies are drawn, then where they start in the region.
layout(SFE_SET(0, 56), std430) buffer TreeBinCounts {
    uint sfeTreeBinCounts[];
};

struct VisibleInstance {
    uint entity;
    uint material;
    uint boneOffset;
    uint _pad;
};
layout(SFE_SET(0, 57), std430) writeonly buffer Visible {
    VisibleInstance visible[];
};
struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
layout(SFE_SET(0, 58), std430) writeonly buffer Commands {
    DrawCommand commands[];
};
// By object: 1 when the copy passed the occlusion test last frame (the occlusion's views only).
layout(SFE_SET(0, 60), std430) buffer TreeLastSeen {
    uint lastSeen[];
};
// The frame's feedback, every view's (SceneCopies::Feedback): the cells drawn as their aggregates, and those wanted made,
// each with its nearest depth, counted past the capacity, which the next frame's is made as large as; then a word a shape,
// the size of place its copies want and the nearest depth any view would draw one as its impostor at (sfeImpostorWanted,
// the least by atomicMin), none at all 0xFFFFFFFF; then kSfeImpostorCounts words a shape, how many copies the views wanted
// it for whose coarsest place that would do is each size, then whose coarsest place as sharp as the picture is (as many as
// walk.shapeCount of each, the same in every walk of a frame).
layout(SFE_SET(0, 61), std430) buffer TreeFeedback {
    uint drawn;
    uint wanted;
    uint capacity;
    uint pad;
    uint entries[]; // drawn cells [0, capacity), then wanted cells and their depths, two words each, then the shapes'
} feedback;
// Where a shape's word starts in the feedback's entries, its count of copies whose coarsest place that would do is `size`,
// and its count of those whose coarsest place as sharp as the picture is `size`.
uint sfeTreeShapeWord(uint shape) {
    return 3u * feedback.capacity + shape;
}
uint sfeTreeShapeCount(uint shape, uint size) {
    return 3u * feedback.capacity + walk.shapeCount + shape * kSfeImpostorCounts + size;
}
uint sfeTreeShapeSharpCount(uint shape, uint size) {
    return sfeTreeShapeCount(shape, kSfeImpostorSizes + size);
}
// The depth a flat view (a shadow cascade's) tells of for a copy it would draw as its impostor: far, so the camera's own
// wants are made first, but kept while it draws them.
const float kSfeTreeFlatWanted = 1.0e6;

// What a pass does (each its own), and for the frame's first walk the feedback emptied with its capacity.
SFE_PUSH_BLOCK TreeStep {
    uint mode;
    uint first;
    uint capacity;
    uint pad;
} step;

// Whether a box lies in the view's planes, or touches one of its spheres (gpu_cull.cs's visibleInView, sfe_scene_cull.glsl's
// tests).
bool sfeTreeSeen(vec3 c, vec3 e) {
    uint count = min(view.shapeCount, 16u);
    if (view.mode == 0u) {
        for (uint i = 0u; i < count; ++i) {
            vec4 s = view.shapes[i];
            if (sfeSceneOutsidePlane(c.x, c.y, c.z, e.x, e.y, e.z, s.x, s.y, s.z, s.w)) {
                return false;
            }
        }
        return true;
    }
    for (uint i = 0u; i < count; ++i) {
        vec4 s = view.shapes[i];
        if (sfeSceneTouchesSphere(c.x, c.y, c.z, e.x, e.y, e.z, s.x, s.y, s.z, s.w)) {
            return true;
        }
    }
    return false;
}

// Whether something of `radius` anywhere in the box lo..hi spans the camera's least pixels (sfeSceneSeenAcross), from the
// box's nearest point to the eye: a cell whose largest copy is a speck even there is not walked into.
bool sfeTreeSeenAcross(float radius, vec3 lo, vec3 hi) {
    vec3 c = (lo + hi) * 0.5;
    vec3 e = (hi - lo) * 0.5;
    return sfeSceneSeenAcross(radius, sfeSceneBoxDistance(c.x, c.y, c.z, e.x, e.y, e.z, view.lodOrigin.x, view.lodOrigin.y, view.lodOrigin.z),
        view.lodOrigin.w, view.leastPixels);
}

// SceneTree::cellTaken and its take of a copy: the copies in this tree are drawn at any distance, so a copy's reach always is.
bool sfeTreeCellTaken(SfeTreeNode node) {
    return sfeSceneWanted(node.mask, walk.viewMask)
        && sfeSceneCellInReach(node.reach.x, node.reach.y, node.reach.z, node.reach.w, view.lodOrigin.x, view.lodOrigin.z)
        && sfeSceneLargeEnough(node.largest, view.texelsPerMetre, view.minTexels)
        && sfeTreeSeenAcross(node.largest, node.lo, node.hi)
        && sfeTreeSeen((node.lo + node.hi) * 0.5, (node.hi - node.lo) * 0.5);
}
bool sfeTreeItemTaken(SfeTreeItem item) {
    vec3 e = (item.hi - item.lo) * 0.5;
    return item.object != kSfeTreeNone && sfeSceneWanted(item.mask, walk.viewMask)
        && sfeSceneLargeEnough(sfeSceneRadius(e.x, e.y, e.z), view.texelsPerMetre, view.minTexels)
        && sfeTreeSeenAcross(sfeSceneRadius(e.x, e.y, e.z), item.lo, item.hi)
        && sfeTreeSeen((item.lo + item.hi) * 0.5, e);
}

// The depth of a box's nearest point along the view, and what an error there shows as.
float sfeTreeDepth(vec3 lo, vec3 hi) {
    vec3 c = (lo + hi) * 0.5;
    vec3 e = (hi - lo) * 0.5;
    return sfeSceneNearestDepth(c.x, c.y, c.z, e.x, e.y, e.z, walk.eye.x, walk.eye.y, walk.eye.z, walk.forward.x, walk.forward.y, walk.forward.z);
}
float sfeTreePixels(float error, float depth) {
    return sfeClusterPixels(error, depth, walk.eye.w, walk.perspective, walk.forward.w);
}

// SceneAggregates::walk's two questions of a cell: whether its aggregate stands in for all under it (it is held), and
// whether it is wanted made -- not held, not known not to stand in, and showing within the threshold as it is known to err,
// else as its voxels' edge, the least it can; either only where its largest copy shows small enough (walk.copyPixels).
bool sfeTreeStands(uint n, SfeTreeNode node, float depth) {
    SfeTreeCell cell = sfeTreeCells[n];
    const uint need = kSfeTreeCellKnown | kSfeTreeCellStands | kSfeTreeCellHeld;
    return walk.voxels != 0u && (cell.flags & need) == need && sfeSceneStandsIn(sfeTreePixels(cell.error, depth), walk.threshold, cell.kinds,
        walk.viewMask, sfeTreePixels(node.largest, depth), walk.copyPixels);
}
bool sfeTreeWants(uint n, SfeTreeNode node, float depth) {
    SfeTreeCell cell = sfeTreeCells[n];
    if (walk.voxels == 0u || (cell.flags & kSfeTreeCellHeld) != 0u) {
        return false;
    }
    bool known = (cell.flags & kSfeTreeCellKnown) != 0u;
    if (known && (cell.flags & kSfeTreeCellStands) == 0u) {
        return false;
    }
    float error = known ? cell.error : walk.finestEdge * exp2(float(node.level)) / walk.cellVoxels;
    return sfeSceneStandsIn(sfeTreePixels(error, depth), walk.threshold, known ? cell.kinds : node.mask, walk.viewMask, sfeTreePixels(node.largest, depth),
        walk.copyPixels);
}

// Whether a box lies wholly behind the depth pyramid (gpu_cull.cs's occluded).
bool sfeTreeOccluded(vec3 center, vec3 extents) {
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    float nearest = 1.0;
    for (int c = 0; c < 8; ++c) {
        vec3 corner = center + extents * vec3((c & 1) != 0 ? 1.0 : -1.0, (c & 2) != 0 ? 1.0 : -1.0, (c & 4) != 0 ? 1.0 : -1.0);
        precise vec4 clip = view.viewProj * vec4(corner, 1.0);
        if (clip.w <= 1e-4) {
            return false;
        }
        precise vec3 ndc = clip.xyz / clip.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        nearest = min(nearest, ndc.z);
    }
    precise float depth = nearest * 0.5 + 0.5;
    if (depth <= 0.0) {
        return false;
    }
    vec2 size = vec2(view.depthWidth, view.depthHeight);
    ivec2 maxPixel = ivec2(size) - 1;
    ivec2 p0 = clamp(ivec2(floor((lo * 0.5 + 0.5) * size)) - 1, ivec2(0), maxPixel);
    ivec2 p1 = clamp(ivec2(floor((hi * 0.5 + 0.5) * size)) + 1, ivec2(0), maxPixel);
    int span = max(p1.x - p0.x, p1.y - p0.y) + 1;
    int level = clamp(int(ceil(log2(float(span)))) - 2, 0, int(view.levels) - 1);
    uint w = max(view.depthWidth >> 1, 1u);
    uint h = max(view.depthHeight >> 1, 1u);
    for (int l = 0; l < level; ++l) {
        w = max(w >> 1, 1u);
        h = max(h >> 1, 1u);
    }
    uint x0 = min(uint(p0.x) >> uint(level + 1), w - 1u);
    uint x1 = min(uint(p1.x) >> uint(level + 1), w - 1u);
    uint y0 = min(uint(p0.y) >> uint(level + 1), h - 1u);
    uint y1 = min(uint(p1.y) >> uint(level + 1), h - 1u);
    uint offset = view.levelOffsets[level];
    float farthest = 0.0;
    for (uint y = y0; y <= y1; ++y) {
        for (uint x = x0; x <= x1; ++x) {
            farthest = max(farthest, pyramid[offset + y * w + x]);
        }
    }
    return depth > farthest;
}
#endif
