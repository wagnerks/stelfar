#ifndef SFE_VOXEL_GLSL
#define SFE_VOXEL_GLSL
// How a voxel of a far representation (assetsModule/modelModule/VoxelModel.h: a model's voxels, and a cell's aggregate of
// everything under it, renderModule/SceneAggregates.h) is seen, and which of a copy's levels a view draws: one text for the
// GPU and for C++ (renderModule/VoxelRule.h), whose tests measure the voxels against the triangles they stand for. Written
// in what GLSL and C++ share, as sfe_cluster_lod.glsl: scalars, uint, bool, f-suffixed literals, no vectors and no
// includes; every function SFE_VOXEL_FN, which C++ makes inline.
#ifndef SFE_VOXEL_FN
#define SFE_VOXEL_FN
#endif

// How much of the light going along a direction (dx, dy, dz, in the voxel's own axes, of any length) a voxel drawn as its
// box stops, from the share it stops of the light along each of its axes (cx, cy, cz: Voxel::cover over 255). What is in
// it is taken as a medium: along each axis as thick as its cover says (a full cover thick past any light), along a
// direction between them as thick as the axes' thicknesses by the direction's parts, over the box's mean chord that way
// (its volume over its outline). Exact along the axes; what lies flat along a side is stopped by its share of the side
// from every way, leaves turned every way as much from every way, a full box wholly.
SFE_VOXEL_FN float sfeVoxelThickness(float c) {
    if (c >= 1.0f) {
        return 16.0f;
    }
    return -log(1.0f - max(c, 0.0f));
}

SFE_VOXEL_FN float sfeVoxelOpacity(float cx, float cy, float cz, float dx, float dy, float dz) {
    float sum = abs(dx) + abs(dy) + abs(dz);
    if (sum <= 0.0f) {
        return 0.0f;
    }
    float tx = sfeVoxelThickness(cx) * dx;
    float ty = sfeVoxelThickness(cy) * dy;
    float tz = sfeVoxelThickness(cz) * dz;
    return 1.0f - exp(-sqrt(tx * tx + ty * ty + tz * tz) / sum);
}

// How a voxel is drawn. One whose surface's normals agree is a sheet: drawn as the piece of its plane inside the box, as
// opaque as the sheet is (sfeVoxelSheetAlpha), so the pieces of a wall in a row of voxels meet edge to edge and the wall
// stays whole from every side, however it lies across them. Its own covers say how much it stops, not where: a body's face
// is a sheet too, the body behind it stopping what goes past the face's plane, as any ray into the body comes in through
// its surface. Anything else -- leaves every way, a body's inside, a corner of two walls -- is drawn as the box, as opaque
// as sfeVoxelOpacity says from where it is seen.
//
// Each voxel keeps its plane a little off the surface's -- its normal in two bytes, its offset in one --, so the pieces of
// two voxels a surface runs across would part at their face by as much, and a seam of light run along the surface where
// the face cuts it. A piece is drawn over the box grown by the most its plane strays from the surface within it
// (kSfeVoxelSheetReach, sfeVoxelSheetHolds): the two overlap instead, by no more than that hair.
const float kSfeVoxelSheetAgreement = 0.75f; // agreement (Voxel::spread's low bits over 127) a sheet has at the least
const float kSfeVoxelHalfDiagonal = 0.8660254f; // Voxel::plane's 1 and 255, a voxel's edges
// How far past its box a sheet's piece is drawn, in edges: the normal turned by its bytes' step (0.01645 radians at the
// most) over the box's diagonal, from the point the plane is kept through to the farthest of its piece, and half the
// offset's step (kSfeVoxelHalfDiagonal / 127).
const float kSfeVoxelSheetReach = 0.032f;

// Whether a sheet voxel draws the point (px, py, pz) of its plane, from its centre in edges.
SFE_VOXEL_FN bool sfeVoxelSheetHolds(float px, float py, float pz) {
    return max(abs(px), max(abs(py), abs(pz))) <= 0.5f + kSfeVoxelSheetReach;
}

// Of the unit square centred on 0, the share where p |u| + q |v| -- p, q >= 0 the parts of a line's normal -- is no more
// than t: as p u + q v runs from -(p + q) / 2 to (p + q) / 2, the area under it.
SFE_VOXEL_FN float sfeVoxelStripBelow(float t, float p, float q) {
    float a = min(p, q);
    float b = max(p, q);
    float x = t + 0.5f * (a + b);
    if (b <= 0.0f) {
        return x >= 0.0f ? 1.0f : 0.0f;
    }
    if (x <= 0.0f) {
        return 0.0f;
    }
    if (x >= a + b) {
        return 1.0f;
    }
    if (a <= 1.0e-6f * b) {
        return x / b;
    }
    if (x <= a) {
        return x * x / (2.0f * a * b);
    }
    if (x <= b) {
        return (x - 0.5f * a) / b;
    }
    float y = a + b - x;
    return 1.0f - y * y / (2.0f * a * b);
}

// The area of the piece of a plane inside a unit box centred on 0: the plane of the unit normal (nx, ny, nz) at `offset`
// from the centre. Taken across its normal's largest part: the box's square there, between the two lines the box's
// faces along that axis cut it at, over that part.
SFE_VOXEL_FN float sfeVoxelSheetArea(float nx, float ny, float nz, float offset) {
    float ax = abs(nx);
    float ay = abs(ny);
    float az = abs(nz);
    float w = ax;
    float p = ay;
    float q = az;
    if (ay >= ax && ay >= az) {
        w = ay;
        p = ax;
        q = az;
    }
    else if (az >= ax && az >= ay) {
        w = az;
        p = ax;
        q = ay;
    }
    if (w <= 0.0f) {
        return 0.0f;
    }
    float high = sfeVoxelStripBelow(offset + 0.5f * w, p, q);
    float low = sfeVoxelStripBelow(offset - 0.5f * w, p, q);
    return (high - low) / w;
}

// What a voxel stops of the light along its own normal, of its whole face square: the sheet's opacity times its area.
SFE_VOXEL_FN float sfeVoxelSheetStops(float cx, float cy, float cz, float nx, float ny, float nz) {
    return cx * abs(nx) + cy * abs(ny) + cz * abs(nz);
}

// Whether a voxel is drawn as a sheet: its normals agree (`agreement` 0..1), and it stops light along its normal.
SFE_VOXEL_FN bool sfeVoxelIsSheet(float cx, float cy, float cz, float nx, float ny, float nz, float agreement) {
    return agreement >= kSfeVoxelSheetAgreement && sfeVoxelSheetStops(cx, cy, cz, nx, ny, nz) > 0.0f;
}

// How opaque a sheet voxel's piece of plane is: what it stops over the piece's area (sfeVoxelSheetArea, `offset` the
// plane's from the centre, in edges), no more than whole.
SFE_VOXEL_FN float sfeVoxelSheetAlpha(float cx, float cy, float cz, float nx, float ny, float nz, float offset) {
    float area = sfeVoxelSheetArea(nx, ny, nz, offset);
    if (area <= 1.0e-4f) {
        return 0.0f;
    }
    return min(sfeVoxelSheetStops(cx, cy, cz, nx, ny, nz) / area, 1.0f);
}

// Voxel::plane (1..255) as the plane's offset from the centre, in edges.
SFE_VOXEL_FN float sfeVoxelPlaneOffset(uint plane) {
    return (float(plane) - 128.0f) / 127.0f * kSfeVoxelHalfDiagonal;
}

// Which of a copy's voxel levels a view draws it at by itself, each level's voxels twice the edge of the one before
// (VoxelModel::levels), counted from the finest it is drawn at by itself (VoxelModel::alone: those finer are the cells'
// only): `pixels` what a voxel of that level shows as (sfeClusterPixels of its edge times the copy's largest stretch, at
// the copy's nearest point), `levels` how many there are from it. The coarsest whose voxels show within `threshold`;
// `levels` when not even the finest does, the copy then drawn by its triangles. Doubled step by step, as the GPU and the
// CPU both double a float exactly, so the two never part at a level's edge.
SFE_VOXEL_FN uint sfeVoxelLevel(float pixels, float threshold, uint levels) {
    if (levels == 0u || !(pixels <= threshold)) {
        return levels;
    }
    uint level = 0u;
    float shown = pixels;
    while (level + 1u < levels && shown * 2.0f <= threshold) {
        shown = shown * 2.0f;
        level = level + 1u;
    }
    return level;
}
#endif
