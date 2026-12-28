#ifndef SFE_SCENE_GLSL
#define SFE_SCENE_GLSL
#include "sfe_shared.glsl"
// The scene's copies as every shader that culls, measures or draws them reads them: the transforms and the bones, the copies'
// records (SfeSceneInstance), the records of the copies drawn, which a draw's instances are (SfeInstance), the draws'
// commands, and a copy's box in the world. Written once here, so a cull, the streaming's measure and a vertex shader
// cannot read one copy two ways; the records are GpuScene's too (GpuScene.h, their C++ home). Include after sfe.glsl.

// One record per drawn instance, addressed by SFE_INSTANCE_ID: what a cull writes for each copy it keeps, and what a
// clustered draw's records are (sfe_clusters.glsl), whose last two words give the cluster's vertices (sfe_vertex_input.glsl).
struct SfeInstance {
    uint entity;     // index into the transform buffer
    uint material;   // index into sfe_material.glsl's table
    uint boneOffset; // first of the entity's matrices in the bone buffer
    uint cluster;    // a cluster's record: where its vertices are; for a copy drawn whole 0, or the side of it drawn (kSfe...Side)
};

// The side a transparent copy is drawn by (gpu_glass.cs draws the two apart): in its record, and handed on
// in the top bits of vMaterial, which sfe_transparent.glsl takes off.
const uint kSfeOuterSide = 0x80000000u;
const uint kSfeInnerSide = 0x40000000u;

// A copy in a list of the scene's: its entity, its mesh's entry, its material and its bones.
struct SfeSceneInstance {
    uint entity;
    uint mesh;
    uint material;
    uint boneOffset;
};

// A batch of a list: all its copies of one mesh's entry in one draw group, a range of `instances`.
struct SfeBatch {
    uint firstInstance;
    uint instanceCount;
    uint mesh;
    uint kind; // what it is: kSfeBatch* (sfe_batch_kind.glsl, renderModule/BatchKind.h)
};

// An indexed indirect draw's command, as every backend's indirect draw reads it.
struct SfeDrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};

#ifndef SFE_SHARED_TYPES
#include "sfe_gpu_meshes.glsl"

// Each entity's transform, by its index.
layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};
// The copies' bones, a copy's from its boneOffset, each a bone's pose times its offset: the mesh's rest space to the posed.
// A skinned mesh with pose bounds (GpuMesh::skinned = 2 + slot) has them at the matrix `slot + 1` before its bones: column 0
// xyz the least, column 1 the most, and the least past the most while nothing has written them.
layout(SFE_SET(0, 2), std430) readonly buffer bonesMatrices {
    mat4 bones[];
};

layout(SFE_SET(0, 3), std430) readonly buffer SfeInstances {
    SfeInstance sfeInstances[];
};

layout(SFE_SET(0, 27), std430) readonly buffer Instances {
    SfeSceneInstance instances[];
};

layout(SFE_SET(0, 28), std430) readonly buffer Batches {
    SfeBatch batches[];
};

// The box (centre, half extents) round a box of `localCenter` and `localExtents` in the space of transform m.
void sfeWorldBox(mat4 m, vec3 localCenter, vec3 localExtents, out vec3 center, out vec3 extents) {
    center = (m * vec4(localCenter, 1.0)).xyz;
    extents = abs(m[0].xyz) * localExtents.x + abs(m[1].xyz) * localExtents.y + abs(m[2].xyz) * localExtents.z;
}

// A copy of `mesh` placed by m, in the world, with no pose: its bounds, a skinned mesh's widened for what its animation may
// move (sfeSkinnedInflated).
void sfeMeshWorldBox(GpuMesh mesh, mat4 m, out vec3 center, out vec3 extents) {
    sfeWorldBox(m, (mesh.boundsMin + mesh.boundsMax) * 0.5, (mesh.boundsMax - mesh.boundsMin) * 0.5, center, extents);
    if (mesh.skinned != 0u) {
        extents = sfeSkinnedInflated(extents);
    }
}

// A copy of `mesh` placed by m with its bones from boneOffset, in the world: a skinned mesh with pose bounds by the pose
// they hold once written, else as sfeMeshWorldBox.
void sfeCopyWorldBox(GpuMesh mesh, mat4 m, uint boneOffset, out vec3 center, out vec3 extents) {
    if (mesh.skinned >= 2u && boneOffset >= mesh.skinned - 1u) {
        mat4 pose = bones[boneOffset - (mesh.skinned - 1u)];
        if (pose[0].x <= pose[1].x) {
            sfeWorldBox(m, (pose[0].xyz + pose[1].xyz) * 0.5, (pose[1].xyz - pose[0].xyz) * 0.5, center, extents);
            return;
        }
    }
    sfeMeshWorldBox(mesh, m, center, extents);
}

// Whether that copy stands in a pose of its skeleton's: its box is by the pose.
bool sfeCopyPosed(GpuMesh mesh, uint boneOffset) {
    if (mesh.skinned < 2u || boneOffset < mesh.skinned - 1u) {
        return false;
    }
    uint slot = boneOffset - (mesh.skinned - 1u);
    return bones[slot][0].x <= bones[slot][1].x;
}

// How far `from` is from the box round `center`, `extents` to each side, as what is placed by m stands, turned and scaled with
// it: the box round it in the world is up to twice as wide for a thing turned aslant.
float sfeTurnedBoxDistance(mat4 m, vec3 center, vec3 extents, vec3 from) {
    vec3 away = from - (m * vec4(center, 1.0)).xyz;
    vec3 size = vec3(length(m[0].xyz), length(m[1].xyz), length(m[2].xyz));
    vec3 along = abs(vec3(dot(away, m[0].xyz), dot(away, m[1].xyz), dot(away, m[2].xyz))) / max(size, vec3(1e-9));
    return length(max(along - extents * size, vec3(0.0)));
}

// That of a copy of `mesh` placed by m, with no pose (sfeMeshWorldBox): the bones are not read.
float sfeMeshDistance(GpuMesh mesh, mat4 m, vec3 from) {
    vec3 extents = (mesh.boundsMax - mesh.boundsMin) * 0.5;
    return sfeTurnedBoxDistance(m, (mesh.boundsMin + mesh.boundsMax) * 0.5, mesh.skinned != 0u ? sfeSkinnedInflated(extents) : extents, from);
}

// That of a copy with its bones from boneOffset (sfeCopyWorldBox).
float sfeCopyDistance(GpuMesh mesh, mat4 m, uint boneOffset, vec3 from) {
    if (!sfeCopyPosed(mesh, boneOffset)) {
        return sfeMeshDistance(mesh, m, from);
    }
    mat4 pose = bones[boneOffset - (mesh.skinned - 1u)];
    return sfeTurnedBoxDistance(m, (pose[0].xyz + pose[1].xyz) * 0.5, (pose[1].xyz - pose[0].xyz) * 0.5, from);
}
#endif
#endif
