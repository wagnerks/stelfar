#ifndef SFE_SCENE_TREE_GLSL
#define SFE_SCENE_TREE_GLSL
#include "sfe_shared.glsl"
// The scene's copies in their tree on the GPU (renderModule/SceneCopies.h): what the walk of a view reads (scene_*.cs) and
// what draws the voxels it finds (voxel.vs, voxel.fs). Its records are the C++'s too, std430: SceneTree.h is the home of
// this text, which SceneCopies and SceneImpostors write by as well. Included after sfe.glsl. The walk binds these in set 0 with the rest of its own; the voxels' and impostors' draw in set 1
// (SFE_TREE_SET), read only (SFE_TREE_OUT readonly), the pass's frame set being its set 0.
const uint kSfeTreeNone = 0xFFFFFFFFu;

// A cell of the tree. A cell freed and not taken again has level kSfeTreeNone; its children kSfeTreeNone where none is
// (SceneTree sets them so: an array has no default here).
struct SfeTreeNode {
    vec3 lo;
    uint firstItem;
    vec3 hi;
    uint itemCount;
    vec4 reach;      // least x, least z, most x, most z
    uint mask;
    float largest;
    uint level SFE_INIT(kSfeTreeNone);  // kSfeTreeNone: a freed slot
    uint parent SFE_INIT(kSfeTreeNone); // kSfeTreeNone for a root
    uint children[8];
};

// A copy in its cell's run: its box, its object (kSfeTreeNone where no cell holds the slot), its kinds.
struct SfeTreeItem {
    vec3 lo;
    uint object SFE_INIT(kSfeTreeNone);
    vec3 hi;
    uint mask;
};

// What a view needs of a cell's aggregate: what it errs by and the kinds every copy under it is
// drawn into when known, and where its bricks lie in the cells' pools when it is there.
const uint kSfeTreeCellKnown = 1u;    // error and kinds are of the cell as it is now
const uint kSfeTreeCellStands = 2u;   // and it stands in for what is under it
const uint kSfeTreeCellHeld = 4u;     // its bricks are in the pools
const uint kSfeTreeCellWorded = 8u;   // a copy its voxels are of has words of its own (SceneCopies::setWorded)
struct SfeTreeCell {
    float error;
    uint kinds;
    uint flags;
    uint brickCount;
    uint firstBrick;    // in the cells' brick pool
    uint firstVoxel;    // added to each brick's firstVoxel: in the cells' voxel pool
    uint firstSource;   // its sources (CellAggregate::sources) in the cells' source pool
    float edge;         // a voxel's edge, metres
    vec4 origin;        // xyz the low corner of its voxel (0, 0, 0)
};

// A shape the copies are of (GpuScene::addShape): its parts and its model's voxels (kSfeTreeNone none).
struct SfeTreeShape {
    uint firstPart;
    uint partCount;
    uint model SFE_INIT(kSfeTreeNone);
    uint pad;
};

// A part of a shape: its material's entry, its mesh (its chain's first level), its bins -- the G-buffer's without the near
// fade and with it, the shadows', and the G-buffer's two for a copy with words of its own -- each its chain's first
// level's, the rest after it (kSfeTreeNone none); a bin of a group drawn by its clusters (GpuScene::DrawGroup::clustered)
// its first level's alone, marked by kSfeTreeClusteredBin (SceneCopies::kClusteredBin).
const uint kSfeTreeClusteredBin = 0x40000000u;
struct SfeTreePart {
    uint material;
    uint mesh;
    uint lodCount SFE_INIT(1u);
    uint binPlain SFE_INIT(kSfeTreeNone);
    uint binNear SFE_INIT(kSfeTreeNone);
    uint binShadow SFE_INIT(kSfeTreeNone);
    uint binPlainWorded SFE_INIT(kSfeTreeNone);
    uint binNearWorded SFE_INIT(kSfeTreeNone);
};

// A model's voxels (VoxelModel) in the models' pools: its levels' records from firstLevel, finest first.
struct SfeTreeModel {
    uint firstLevel;
    uint levelCount;
    uint alone;
    uint pad;
};

struct SfeTreeLevel {
    vec3 origin;
    float edge;
    uint firstBrick;   // in the models' brick pool
    uint brickCount;
    uint firstVoxel;   // added to each brick's firstVoxel: in the models' voxel pool
    uint pad;
};

// A shape's impostor (SceneImpostors, sfe_impostor.glsl), by shape: the sphere its frames are pictures of, in the shape's
// own space; the box round its parts, which its cards are cut to; its layer of the impostors' pictures (kSfeTreeNone while
// it has none) and its place in it (sfeImpostorPlace); its kind (kSfeImpostorHemi); what the one made strays from the
// shape by, in its units (sfeImpostorErrorAt of its place's size; 0 while none is), and what its finest would
// (sfeImpostorError; 0 for a shape that has no impostor); and the material its cards sway as (kSfeTreeNone: they stand
// still).
struct SfeTreeImpostor {
    vec3 centre;
    float radius;
    vec3 lo;
    uint layer SFE_INIT(kSfeTreeNone);
    vec3 hi;
    uint flags;
    float error;
    uint sway SFE_INIT(kSfeTreeNone);
    float best;
    uint place;
};

// The streaming's measure of the tree's copies (scene_need.cs) for one view.
struct SfeSceneNeedStep {
    vec4 eye;            // xyz the player's camera, w the pixels a metre covers a metre away
    uint itemCount;      // the tree's copies' slots
    uint words;          // the materials' words: 0 none measured
    float nearest;
    float lead;
    uint seenKnown;      // 1: lastSeen says which were seen; 0: every copy counts as seen
    uint meshBase;       // where the meshes' words start
    uint meshWords;      // and how many there are: 0 none measured
    float pixelsPerUnit; // the pixels a unit of radius covers a unit away (sfeLodPixelsPerUnit, the camera's)
    float voxelThreshold; // the G-buffer walk's for voxels: 0 none drawn
    float nearPlane;      // the camera's
    float cornerCos;      // the cosine of the angle from its axis to a corner of its screen
    float shadowScale;    // the pixels a caster counts as, of the camera's (gpu_need.cs's levelScale of the shadow list)
};

#ifndef SFE_SHARED_TYPES
#ifndef SFE_TREE_SET
#define SFE_TREE_SET 0
#endif
#ifndef SFE_TREE_OUT
#define SFE_TREE_OUT
#endif








// What a view draws as voxels: a copy at one of its model's levels, or a cell's aggregate.
const uint kSfeTreeItemCopy = 0u;
const uint kSfeTreeItemCell = 1u;

layout(SFE_SET(SFE_TREE_SET, 42), std430) readonly buffer TreeCells {
    SfeTreeCell sfeTreeCells[];
};
// By object: the shape it is drawn as (kSfeTreeNone for none), with kSfeTreeWorded above it where it has words of its own
// (EntityUser, SceneCopies::setWorded). Read through sfeTreeShapeOf and sfeTreeWorded.
const uint kSfeTreeWorded = 0x80000000u;
layout(SFE_SET(SFE_TREE_SET, 43), std430) readonly buffer TreeShapeOf {
    uint sfeTreeShapeWords[];
};
uint sfeTreeShapeOf(uint object) {
    uint word = sfeTreeShapeWords[object];
    return word == kSfeTreeNone ? kSfeTreeNone : word & ~kSfeTreeWorded;
}
bool sfeTreeWorded(uint object) {
    uint word = sfeTreeShapeWords[object];
    return word != kSfeTreeNone && (word & kSfeTreeWorded) != 0u;
}
layout(SFE_SET(SFE_TREE_SET, 44), std430) readonly buffer TreeShapes {
    SfeTreeShape sfeTreeShapes[];
};
layout(SFE_SET(SFE_TREE_SET, 45), std430) readonly buffer TreeParts {
    SfeTreePart sfeTreeParts[];
};
layout(SFE_SET(SFE_TREE_SET, 47), std430) readonly buffer TreeModels {
    SfeTreeModel sfeTreeModels[];
};
layout(SFE_SET(SFE_TREE_SET, 48), std430) readonly buffer TreeLevels {
    SfeTreeLevel sfeTreeLevels[];
};
// Bricks (VoxelBrick, five words each): the models', the cells'.
layout(SFE_SET(SFE_TREE_SET, 49), std430) readonly buffer TreeModelBricks {
    uint sfeTreeModelBricks[];
};
layout(SFE_SET(SFE_TREE_SET, 50), std430) readonly buffer TreeCellBricks {
    uint sfeTreeCellBricks[];
};
// Voxels (Voxel, four words each), the models' and the cells'; and the cells' sources: the objects their voxels are of.
layout(SFE_SET(SFE_TREE_SET, 62), std430) readonly buffer TreeModelVoxels {
    uvec4 sfeTreeModelVoxels[];
};
layout(SFE_SET(SFE_TREE_SET, 63), std430) readonly buffer TreeCellVoxels {
    uvec4 sfeTreeCellVoxels[];
};
layout(SFE_SET(SFE_TREE_SET, 64), std430) readonly buffer TreeCellSources {
    uint sfeTreeCellSources[];
};
// The view's voxel items: x kSfeTreeItemCopy or kSfeTreeItemCell, y the copy's object or the cell, z a copy's level
// (its record's index in sfeTreeLevels).
layout(SFE_SET(SFE_TREE_SET, 54), std430) SFE_TREE_OUT buffer TreeVoxelItems {
    uvec4 sfeTreeVoxelItems[];
};
// The view's bricks to draw: x its voxel item, y its brick in its pool, z its occupied sub-box (sfeTreeBoxOf), w 1 to draw
// it in a flat colour by what it is (the walk's show). Those of copies with no words of their own first, from 0, those of
// copies with words (a copy's, or a cell's with kSfeTreeCellWorded) after walk.brickCapacity: each drawn by its own variant
// of the fragment shader, the first by the one that reads no words (SFE_NO_WORDS).
layout(SFE_SET(SFE_TREE_SET, 59), std430) SFE_TREE_OUT buffer TreeBricks {
    uvec4 sfeTreeBricks[];
};

layout(SFE_SET(SFE_TREE_SET, 66), std430) readonly buffer TreeImpostors {
    SfeTreeImpostor sfeTreeImpostors[];
};
// The view's copies drawn as their impostors: x the copy's object, y its shape, with kSfeTreeShown above it to draw it in a
// flat colour (the walk's show). Those with no words of their own first, from 0, those with after walk.impostorCapacity,
// as the bricks.
const uint kSfeTreeShown = 0x80000000u;
layout(SFE_SET(SFE_TREE_SET, 67), std430) SFE_TREE_OUT buffer TreeImpostorItems {
    uvec2 sfeTreeImpostorItems[];
};

// A brick read from a pool (VoxelBrick): its place among its level's bricks, its voxels' bits and the first of them.
struct SfeTreeBrick {
    ivec3 place;
    uint count;
    uvec2 occupied;
    uint firstVoxel;
};
SfeTreeBrick sfeTreeBrickOf(uint w0, uint w1, uint w2, uint w3, uint w4) {
    SfeTreeBrick b;
    b.place = ivec3(int(w0 << 16) >> 16, int(w0) >> 16, int(w1 << 16) >> 16);
    b.count = w1 >> 16;
    b.occupied = uvec2(w2, w3);
    b.firstVoxel = w4;
    return b;
}
SfeTreeBrick sfeTreeModelBrick(uint index) {
    uint at = index * 5u;
    return sfeTreeBrickOf(sfeTreeModelBricks[at], sfeTreeModelBricks[at + 1u], sfeTreeModelBricks[at + 2u], sfeTreeModelBricks[at + 3u],
        sfeTreeModelBricks[at + 4u]);
}
SfeTreeBrick sfeTreeCellBrick(uint index) {
    uint at = index * 5u;
    return sfeTreeBrickOf(sfeTreeCellBricks[at], sfeTreeCellBricks[at + 1u], sfeTreeCellBricks[at + 2u], sfeTreeCellBricks[at + 3u],
        sfeTreeCellBricks[at + 4u]);
}

// Whether voxel (i, j, k) of a brick (each 0..3) is there, and how many of its voxels come before it: its voxel is the
// brick's firstVoxel plus that.
bool sfeTreeBrickHas(uvec2 occupied, uint bit) {
    return ((bit < 32u ? occupied.x : occupied.y) >> (bit & 31u) & 1u) != 0u;
}
uint sfeTreeBrickRank(uvec2 occupied, uint bit) {
    if (bit < 32u) {
        return bitCount(occupied.x & ((1u << bit) - 1u));
    }
    return bitCount(occupied.x) + bitCount(occupied.y & ((1u << (bit - 32u)) - 1u));
}

// The least and the most of the brick's voxels along each axis (0..3 each), packed three bits apiece into a word: what it
// is drawn over, rather than its whole 4x4x4.
uint sfeTreeBoxOf(uvec2 occupied) {
    // The voxels of slice s along x are bits s, s+4, ...; along y bits 4s..4s+3 of each 16; along z the 16 bits of word s / 2.
    const uint xSlice = 0x11111111u;
    const uint ySlice = 0x000F000Fu;
    uint lo = 0u;
    uint hi = 0u;
    uvec3 least = uvec3(3u);
    uvec3 most = uvec3(0u);
    for (uint s = 0u; s < 4u; ++s) {
        bool x = ((occupied.x | occupied.y) & (xSlice << s)) != 0u;
        bool y = ((occupied.x | occupied.y) & (ySlice << (4u * s))) != 0u;
        uint word = s < 2u ? occupied.x : occupied.y;
        bool z = ((word >> (16u * (s & 1u))) & 0xFFFFu) != 0u;
        if (x) {
            least.x = min(least.x, s);
            most.x = max(most.x, s);
        }
        if (y) {
            least.y = min(least.y, s);
            most.y = max(most.y, s);
        }
        if (z) {
            least.z = min(least.z, s);
            most.z = max(most.z, s);
        }
    }
    return least.x | (least.y << 3u) | (least.z << 6u) | (most.x << 9u) | (most.y << 12u) | (most.z << 15u);
}
// Its box in voxels of its level from the level's origin: [lo, hi).
void sfeTreeBoxBounds(SfeTreeBrick brick, uint box, out vec3 lo, out vec3 hi) {
    uvec3 least = uvec3(box & 7u, (box >> 3u) & 7u, (box >> 6u) & 7u);
    uvec3 most = uvec3((box >> 9u) & 7u, (box >> 12u) & 7u, (box >> 15u) & 7u);
    lo = vec3(brick.place * 4) + vec3(least);
    hi = vec3(brick.place * 4) + vec3(most) + 1.0;
}

// A voxel's words as Voxel lays them.
struct SfeTreeVoxel {
    vec3 cover;       // 0..1 along x, y, z
    float occlusion;  // 0..1, none at 1
    vec3 albedo;      // sRGB 0..1
    uint part;
    vec3 normal;      // unit
    float agreement;  // 0..1
    bool twoSided;
    uint plane;
    float height;     // metres above its root
    float roughness;
    float metalness;
    uint source;
};
vec3 sfeTreeVoxelNormal(uint x, uint y) {
    float ox = max(float(x) - 128.0, -127.0) / 127.0;
    float oy = max(float(y) - 128.0, -127.0) / 127.0;
    float oz = 1.0 - abs(ox) - abs(oy);
    if (oz < 0.0) {
        float fx = (1.0 - abs(oy)) * (ox >= 0.0 ? 1.0 : -1.0);
        float fy = (1.0 - abs(ox)) * (oy >= 0.0 ? 1.0 : -1.0);
        ox = fx;
        oy = fy;
    }
    return normalize(vec3(ox, oy, oz));
}
SfeTreeVoxel sfeTreeVoxelOf(uvec4 w) {
    SfeTreeVoxel v;
    v.cover = vec3(float(w.x & 255u), float((w.x >> 8u) & 255u), float((w.x >> 16u) & 255u)) / 255.0;
    v.occlusion = float(w.x >> 24u) / 255.0;
    v.albedo = vec3(float(w.y & 255u), float((w.y >> 8u) & 255u), float((w.y >> 16u) & 255u)) / 255.0;
    v.part = w.y >> 24u;
    v.normal = sfeTreeVoxelNormal(w.z & 255u, (w.z >> 8u) & 255u);
    v.agreement = float((w.z >> 16u) & 127u) / 127.0;
    v.twoSided = ((w.z >> 23u) & 1u) != 0u;
    v.plane = w.z >> 24u;
    v.height = float(w.w & 255u) * 0.25;
    v.roughness = float((w.w >> 12u) & 15u) / 15.0;
    v.metalness = float((w.w >> 8u) & 15u) / 15.0;
    v.source = w.w >> 16u;
    return v;
}

// A point of a copy's model in its level's voxels, and back, by the copy's transform: rotated and scaled, never sheared
// (as GpuScene's copies are), so its columns are at right angles and its inverse is each column over its length squared.
vec3 sfeTreeToModel(mat4 m, vec3 world) {
    vec3 p = world - m[3].xyz;
    return vec3(dot(p, m[0].xyz) / dot(m[0].xyz, m[0].xyz), dot(p, m[1].xyz) / dot(m[1].xyz, m[1].xyz), dot(p, m[2].xyz) / dot(m[2].xyz, m[2].xyz));
}
// A normal of the model's as the world has it: each column over its length squared (the inverse's transpose).
vec3 sfeTreeNormalToWorld(mat4 m, vec3 n) {
    return normalize(m[0].xyz * (n.x / dot(m[0].xyz, m[0].xyz)) + m[1].xyz * (n.y / dot(m[1].xyz, m[1].xyz)) + m[2].xyz * (n.z / dot(m[2].xyz, m[2].xyz)));
}

// The most a brick of a swaying copy moves away from where it stands, metres: what its box is grown by where it is culled.
const float kSfeTreeSwayReach = 1.0;

// Where a view's eye is, from its matrix: the point its x, y and w all vanish at (rows 0, 1 and 3); none for a flat view,
// whose rows 0 and 1 do not meet row 3, and then the way it looks, along its depth (row 2), with w 0. What the voxels'
// rays and the impostors' cards are worked out from (voxel.vs, impostor.vs).
vec4 sfeViewEye(mat4 m) {
    vec3 r0 = vec3(m[0][0], m[1][0], m[2][0]);
    vec3 r1 = vec3(m[0][1], m[1][1], m[2][1]);
    vec3 r3 = vec3(m[0][3], m[1][3], m[2][3]);
    float det = dot(r0, cross(r1, r3));
    if (abs(det) < 1e-12 || dot(r3, r3) < 1e-12) {
        return vec4(normalize(vec3(m[0][2], m[1][2], m[2][2])), 0.0);
    }
    vec3 b = -vec3(m[3][0], m[3][1], m[3][3]);
    // Cramer's rule on the rows.
    vec3 c0 = vec3(r0.x, r1.x, r3.x);
    vec3 c1 = vec3(r0.y, r1.y, r3.y);
    vec3 c2 = vec3(r0.z, r1.z, r3.z);
    float d = dot(c0, cross(c1, c2));
    return vec4(dot(b, cross(c1, c2)) / d, dot(c0, cross(b, c2)) / d, dot(c0, cross(c1, b)) / d, 1.0);
}
// The eye of sfeViewEye in a copy's own space (transform m, rotated and scaled): a point, or for a flat view the unit way
// it looks there.
vec4 sfeTreeEyeIn(mat4 m, vec4 eye) {
    if (eye.w > 0.5) {
        return vec4(sfeTreeToModel(m, eye.xyz), 1.0);
    }
    return vec4(normalize(vec3(dot(eye.xyz, m[0].xyz) / dot(m[0].xyz, m[0].xyz), dot(eye.xyz, m[1].xyz) / dot(m[1].xyz, m[1].xyz),
        dot(eye.xyz, m[2].xyz) / dot(m[2].xyz, m[2].xyz))), 0.0);
}
#endif
#endif
