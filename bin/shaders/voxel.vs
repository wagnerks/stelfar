#version 450 core
#ifdef SFE_VOXEL_POINT
#extension GL_ARB_shader_viewport_layer_array : require
#endif
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#include "sfe_wind.glsl"
#define SFE_TREE_SET 1
#define SFE_TREE_OUT readonly
#include "sfe_scene_tree.glsl"
// The scene's voxels (SceneCopies): a brick of the view's list (scene_bricks.cs) a draw of 18 vertices, no vertex buffer --
// the three faces of its occupied box that look towards the eye, the rest flat. voxel.fs walks the eye's ray through its
// voxels from where it meets them. Drawn into the G-buffer as it is, into a shadow cascade (and the sky's cover, which is
// one) as SFE_VOXEL_CASCADE, into a point light's cube face as SFE_VOXEL_POINT.
//
// A brick sways with the wind as its copy's part under its first voxel does (sfeWindSway at its centre): moved whole. Not
// in a point light's map, where no caster sways (pointLightMap.vs).

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};
#if !defined(SFE_VOXEL_POINT)
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
#endif

#if defined(SFE_VOXEL_CASCADE)
layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[6];
};
#include "sfe_cascade_push.glsl"
#elif defined(SFE_VOXEL_POINT)
layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[72];
};
SFE_PUSH_BLOCK Push {
    int face;
} pc;
#else
layout(SFE_SET(0, 8), std430) readonly buffer prevModelMatrices {
    mat4 prevModel[];
};
#endif

// The brick's own voxels: voxel (i, j, k) of it the unit box at (i, j, k).
layout(location = 0) out vec3 vVoxel;        // the vertex in the brick's voxels
layout(location = 1) flat out vec4 vEye;     // the eye in the same (w 1), or the way the view looks there (w 0, flat views)
layout(location = 2) flat out uvec4 vBrick;  // x its first voxel in its pool, y and z its voxels' bits, w its box (sfeTreeBoxOf)
layout(location = 3) flat out uvec4 vOwner;  // x 1 for a cell's, y its copy's object or its cell's first source, z 1 to
                                             // draw it in a flat colour (the brick's w), w then its voxels' edge's bits
layout(location = 4) flat out mat4 vToClip;  // its voxels to the view's clip space
layout(location = 8) flat out mat4 vToWorld; // its voxels to the world
#if !defined(SFE_VOXEL_CASCADE) && !defined(SFE_VOXEL_POINT)
layout(location = 12) out vec4 vClip;        // the face's point now and the frame before, for the motion
layout(location = 13) out vec4 vPrevClip;
#endif

// The material of a copy's part (Voxel::part): the copy's shape's.
uint sfeVoxelMaterial(uint object, uint part) {
    uint shape = sfeTreeShapeOf[object];
    if (shape == kSfeTreeNone) {
        return 0u;
    }
    SfeTreeShape s = sfeTreeShapes[shape];
    return sfeTreeParts[s.firstPart + min(part, max(s.partCount, 1u) - 1u)].material;
}

// Where a view's eye is, from its matrix: the point its x, y and w all vanish at (rows 0, 1 and 3); none for a flat view,
// whose rows 0 and 1 do not meet row 3, and then the way it looks, along its depth (row 2), with w 0.
vec4 sfeVoxelEye(mat4 m) {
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

void main() {
    uint slot = uint(SFE_VERTEX_ID) / 18u;
    uint corner = uint(SFE_VERTEX_ID) % 18u;
    uvec4 entry = sfeTreeBricks[slot];
    uvec4 item = sfeTreeVoxelItems[entry.x];
    bool cell = item.x == kSfeTreeItemCell;
    SfeTreeBrick brick = cell ? sfeTreeCellBrick(entry.y) : sfeTreeModelBrick(entry.y);
    float edge;
    vec3 origin;
    mat4 m = mat4(1.0);
    uint voxelBase;
    uint sourceBase = 0u;
    if (cell) {
        SfeTreeCell c = sfeTreeCells[item.y];
        edge = c.edge;
        origin = c.origin.xyz;
        voxelBase = c.firstVoxel;
        sourceBase = c.firstSource;
    }
    else {
        SfeTreeLevel level = sfeTreeLevels[item.z];
        edge = level.edge;
        origin = level.origin;
        voxelBase = level.firstVoxel;
        m = model[item.y];
    }
    // What it sways as: its first voxel's copy and part.
    uvec4 firstWords = cell ? sfeTreeCellVoxels[voxelBase + brick.firstVoxel] : sfeTreeModelVoxels[voxelBase + brick.firstVoxel];
    SfeTreeVoxel first = sfeTreeVoxelOf(firstWords);
    uint owner = item.y;
    if (cell) {
        owner = first.source < 65535u ? sfeTreeCellSources[sourceBase + first.source] : kSfeTreeNone;
    }
    vec3 lo;
    vec3 hi;
    sfeTreeBoxBounds(brick, entry.z, lo, hi);
    vec3 corner0 = vec3(brick.place * 4);
    lo -= corner0;
    hi -= corner0;
    mat4 voxels = mat4(vec4(edge, 0.0, 0.0, 0.0), vec4(0.0, edge, 0.0, 0.0), vec4(0.0, 0.0, edge, 0.0), vec4(origin + corner0 * edge, 1.0));
    mat4 toWorld = m * voxels;
    vec3 centre = (toWorld * vec4((lo + hi) * 0.5, 1.0)).xyz;
#if !defined(SFE_VOXEL_POINT)
    if (owner != kSfeTreeNone) {
        uint material = sfeVoxelMaterial(owner, first.part);
        toWorld[3].xyz += sfeWindSway(centre, model[owner][3].xyz, material, matrices.wind);
    }
#endif

#if defined(SFE_VOXEL_CASCADE)
    int layer = clamp(params.cascadeLayer, 0, 5);
    mat4 viewProj = lightSpaceMatrices[layer];
#elif defined(SFE_VOXEL_POINT)
    mat4 viewProj = lightSpaceMatrices[pc.face];
#else
    mat4 viewProj = matrices.PV;
#endif
    vec4 eye = sfeVoxelEye(viewProj);
    // The eye in its voxels: toWorld is a copy's transform (rotated and scaled) times a scale and a move.
    vec4 eyeVoxels = eye.w > 0.5 ? vec4(sfeTreeToModel(toWorld, eye.xyz), 1.0)
        : vec4(normalize(vec3(dot(eye.xyz, toWorld[0].xyz) / dot(toWorld[0].xyz, toWorld[0].xyz),
            dot(eye.xyz, toWorld[1].xyz) / dot(toWorld[1].xyz, toWorld[1].xyz),
            dot(eye.xyz, toWorld[2].xyz) / dot(toWorld[2].xyz, toWorld[2].xyz))), 0.0);

    // Face `axis` of the three: its low side when the eye is below it (or looks along it), its high one above (or looking
    // against it); none when the eye is level with it.
    uint axis = corner / 6u;
    uint k = corner % 6u;
    float side = 0.0;
    if (eyeVoxels.w > 0.5) {
        side = eyeVoxels[axis] < lo[axis] ? -1.0 : eyeVoxels[axis] > hi[axis] ? 1.0 : 0.0;
    }
    else {
        side = eyeVoxels[axis] > 1e-6 ? -1.0 : eyeVoxels[axis] < -1e-6 ? 1.0 : 0.0;
    }
    // Two triangles a face: its corners 0 1 2, 2 1 3, each a bit along the face's two other axes.
    const uint kCorner[6] = uint[6](0u, 1u, 2u, 2u, 1u, 3u);
    uint c = side == 0.0 ? 0u : kCorner[k];
    uint u = (axis + 1u) % 3u;
    uint w = (axis + 2u) % 3u;
    vec3 p;
    p[axis] = side < 0.0 ? lo[axis] : hi[axis];
    p[u] = (c & 1u) != 0u ? hi[u] : lo[u];
    p[w] = (c & 2u) != 0u ? hi[w] : lo[w];

    vec4 world = toWorld * vec4(p, 1.0);
    gl_Position = viewProj * world;
#if defined(SFE_VOXEL_CASCADE)
    if (params.nearOnly < 0.5) {
        gl_Position.z = max(gl_Position.z, -gl_Position.w);
    }
#elif defined(SFE_VOXEL_POINT)
    gl_Layer = pc.face;
#else
    SFE_SCENE_CLIP(gl_Position);
    // The frame before: the copy where it was, swaying as it was.
    mat4 before = cell ? mat4(1.0) : prevModel[item.y];
    mat4 beforeWorld = before * voxels;
    if (owner != kSfeTreeNone) {
        uint material = sfeVoxelMaterial(owner, first.part);
        vec3 centreBefore = (beforeWorld * vec4((lo + hi) * 0.5, 1.0)).xyz;
        beforeWorld[3].xyz += sfeWindSway(centreBefore, prevModel[owner][3].xyz, material, matrices.windBefore);
    }
    vClip = matrices.PVNoJitter * world;
    vPrevClip = matrices.prevPVNoJitter * (beforeWorld * vec4(p, 1.0));
#endif
    // No face: every corner the same point, nothing drawn.
    if (side == 0.0) {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
    }
    vVoxel = p;
    vEye = eyeVoxels;
    vBrick = uvec4(voxelBase + brick.firstVoxel, brick.occupied, entry.z);
    vOwner = uvec4(cell ? 1u : 0u, cell ? sourceBase : item.y, entry.w, floatBitsToUint(edge));
#if defined(SFE_VOXEL_CASCADE) || defined(SFE_VOXEL_POINT)
    vToClip = viewProj * toWorld;
#else
    vToClip = matrices.PV * toWorld;
#endif
    vToWorld = toWorld;
}
