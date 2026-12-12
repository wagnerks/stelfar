#ifndef SFE_CLUSTERS_GLSL
#define SFE_CLUSTERS_GLSL
// The cluster pass of one view (SceneClusters), its steps in turn: cluster_gather.cs, cluster_walk.cs, cluster_draws.cs,
// cluster_expand.cs. A clustered draw group (GpuScene::DrawGroup::clustered) draws its meshes by their clusters: the cull
// (gpu_cull.cs) and the tree's walk (scene_copies.cs) give its batches their visible copies as any group's; the gather
// takes them from there as jobs, a copy of a mesh each, and leaves the batches' commands drawing nothing; the walk picks
// each job's clusters by the rule (sfe_cluster_lod.glsl) and the view, and gives each one drawn a slot among the view's
// visible instances and a run of its group's triangles; the draws step writes each group's one command over its run;
// the expand writes the run's indices, each the cluster's slot and the corner of its vertex list it is, which the vertex
// shader reads its vertex by (sfe_vertex_input.glsl). Included after sfe.glsl.
//
// A skinned mesh's copy is walked in its pose (ClusterMesh's "A skinned mesh"): each sphere placed by the bones its part
// names (the pool's skin words, MeshVaoRegistry's ClusterPoolPart) out of the copy's bones -- for culling round where each
// carries it (sfeClusterPosedSphere), for its detail at the nearest of them (sfeClusterPosedPixels) --, a cluster one bone
// carries culled by its cone turned with that bone, and its record giving the copy's bones for its vertices' skin.
#include "sfe_gpu_meshes.glsl"
#include "sfe_cluster_lod.glsl"

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};
// The copies' bones, a copy's from its boneOffset, each a bone's pose times its offset: the mesh's rest space to the posed.
layout(SFE_SET(0, 2), std430) readonly buffer SfeClusterPoses {
    mat4 sfeClusterPoses[];
};
// The pool's skin words: a skinned mesh's clusters' records of bones, four words each (the list of its own, of its own
// group's, of its parent's, and 1 where one bone carries it), and the lists, each its count and its bones (kSfeClusterNoBone
// for none); a list by where its count lies, 0 the empty one.
layout(SFE_SET(0, 96), std430) readonly buffer SfeClusterSkins {
    uint sfeClusterSkins[];
};
const uint kSfeClusterNoBone = 0xFFFFFFFFu;

// A cluster of the registry's pool (MeshVaoRegistry, from ClusterMesh): its spheres in its mesh's space.
struct SfeCluster {
    vec4 bounds;        // round its triangles: for culling
    vec4 cone;          // its normals' cone: xyz the axis, w the cutoff (above 1 culls nothing)
    vec4 lodSelf;       // the sphere the group that made it is measured at
    vec4 lodParent;     // and the group that replaces it
    float selfError;    // 0 for a cluster of the mesh as it is
    float parentError;  // kSfeClusterNever for a root
    uint firstVertex;   // into the pool's vertex lists (sfeClusterVertices)
    uint firstTriangle; // into the pool's triangles
    uint triangleCount;
    uint mesh;          // its mesh's id in the mesh table
    float selfLost;     // what the group that made it has lost: 0 for a cluster of the mesh as it is
    float parentLost;   // and the group that replaces it: kSfeClusterNever for a root
};
layout(SFE_SET(0, 84), std430) readonly buffer SfeClusters {
    SfeCluster sfeClusters[];
};
// A node of a mesh's walk: its children, other nodes, or for a leaf a run of clusters; ids the pool's.
struct SfeClusterNode {
    vec4 bounds;        // holds every cluster's bounds below
    vec4 lodBounds;     // holds every one of their parents' spheres
    float parentError;  // the most of their parents' errors
    uint first;
    uint count;
    uint leaf;
    float parentLost;   // and of what their parents have lost
    uint bones;         // a skinned mesh's: the list of its clusters' bones
    uint lodBones;      // and of their parents' groups'
    uint _pad0;
};
layout(SFE_SET(0, 85), std430) readonly buffer SfeClusterNodes {
    SfeClusterNode sfeClusterNodes[];
};
// Each cluster's triangles, a word each: its three corners among its vertex list, a byte each from the lowest.
layout(SFE_SET(0, 86), std430) readonly buffer SfeClusterTriangles {
    uint sfeClusterTriangles[];
};

// The view's cull (gpu_cull.cs's CullView, the same buffer): its frustum's shapes.
layout(SFE_SET(0, 31), std430) readonly buffer CullView {
    uint mode;
    uint shapeCount;
    uint batchCount;
    uint lodBias;
    vec4 shapes[16];
} view;

// Level 0 is half the depth texture; each level halves the one before, down to 1x1 (GpuScene::buildDepthPyramid).
layout(SFE_SET(0, 33), std430) readonly buffer Pyramid {
    float pyramid[];
};

// The pass's numbers for the view and phase (SceneClusters::Params).
layout(SFE_SET(0, 87), std430) readonly buffer ClusterParams {
    uint phase;            // 0 a view without occlusion, 1 its first phase, 2 its second
    uint entries;          // the list's batches of clustered groups (sfeClusterBatches)
    uint drawCount;        // the list's clustered groups (sfeClusterDraws)
    uint phaseOffset;      // where the phase's commands start among the culled ones
    uint region;           // the first of the view's visible instances the clusters are given
    uint jobCapacity;
    uint visibleCapacity;
    uint triangleCapacity;
    uint deferredCapacity;
    uint occlusion;        // 1: tested against the pyramid, by occlusionViewProj
    uint cones;            // by their cones (SceneClusters::Cones): 1 those facing away from coneEye left out, 2 those facing it
    float threshold;       // the pixels an error may show as
    vec4 eye;              // xyz the player's camera, where errors are measured from; w its pixels a unit a unit away
    float nearPlane;
    float texelsPerMetre;  // a shadow map's texels a metre, 0 for other views
    uint lodBias;          // steps that halve the camera's pixels
    uint walkGroups;       // the walk's workgroups dispatched
    vec4 coneEye;          // xyz the point the cones are seen from (w 0), or the way a light from afar travels (w 1)
    mat4 occlusionViewProj; // the matrix the pyramid was made by
    uint depthWidth;
    uint depthHeight;
    uint levels;
    float lostThreshold;   // the pixels what a group has lost may show as
    uint levelOffsets[16];
} params;

// The pass's counters, kept across the view's phases. Each list's counted past its capacity: what the view's lists are made
// as large as (SceneClusters reads them back after its last phase).
layout(SFE_SET(0, 88), std430) buffer ClusterCounters {
    uint jobs;            // this phase's
    uint visible;         // clusters given a slot, both phases
    uint triangles;       // triangles given a run, both phases
    uint deferred;        // the first phase's clusters hidden by the last frame's depth
    uint phaseFirst;      // the first slot this phase gave
    uint askedJobs;       // the most jobs a phase of the frame asked for
    uint countersPad0;
    uint countersPad1;
    uint expandArgs[4];   // a workgroup a cluster of the phase, at most 65535
} counters;

// A job, two each: a copy of a clustered mesh, its entity's transform, its material, its mesh and its group's draw; then the
// copy's bones (x).
layout(SFE_SET(0, 89), std430) buffer ClusterJobs {
    uvec4 sfeClusterJobs[];
};
// A cluster drawn, by its slot: x the cluster, y its draw, z its place among its draw's triangles.
layout(SFE_SET(0, 90), std430) buffer ClusterPending {
    uvec4 sfeClusterPending[];
};
// A cluster the first phase found hidden by the last frame's depth, tried again in the second, two each: x the cluster, y
// the copy's entity, z its material, w its draw; then x the copy's bones, y its mesh's skin (GpuMesh::clusterSkin), z 1 for
// a skinned mesh's.
layout(SFE_SET(0, 91), std430) buffer ClusterDeferred {
    uvec4 sfeClusterDeferred[];
};
// Two words a draw: its phase's triangles, then where their run starts.
layout(SFE_SET(0, 92), std430) buffer ClusterDrawCounts {
    uint sfeClusterDrawCounts[];
};
// The view's indices of the clusters drawn (SceneClusters' index buffer).
layout(SFE_SET(0, 93), std430) writeonly buffer ClusterIndices {
    uint sfeClusterIndices[];
};
// The list's batches of clustered groups: x the batch, y its group's draw, z its mesh.
layout(SFE_SET(0, 94), std430) readonly buffer ClusterBatches {
    uvec4 sfeClusterBatches[];
};
// The list's clustered groups' draws: x the batch its command goes to, y 1 where its clusters may be culled by their cones.
layout(SFE_SET(0, 95), std430) readonly buffer ClusterDraws {
    uvec2 sfeClusterDraws[];
};

struct VisibleInstance {
    uint entity;
    uint material;
    uint boneOffset;
    uint _pad;
};
// The view's visible instances: the batches' copies read from, the clusters' records written to (sfe_vertex_input.glsl's
// record: its entity and material, then where its vertex list starts in the pool and where its mesh's vertices start; a
// skinned mesh's the copy's bones and where its vertex list starts, the list beginning with where its mesh's vertices do).
layout(SFE_SET(0, 29), std430) buffer Visible {
    VisibleInstance visible[];
};
struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
// The view's culled commands, before gpu_pack.cs packs them (the second phase's after the first's).
layout(SFE_SET(0, 30), std430) buffer Commands {
    DrawCommand commands[];
};

// The largest a mesh's unit is stretched to by the transform: its columns' longest.
float sfeClusterStretch(mat4 m) {
    return max(length(m[0].xyz), max(length(m[1].xyz), length(m[2].xyz)));
}

// Whether every triangle of a cluster, its bounds placed at `centre` and `radius`, faces away from the cones' eye
// (ClusterMesh's cone, the axis turned as the mesh is, the transform kept from mirroring, as a one-sided group's culling
// takes it), or with `toward` every one faces it: the axis turned round, as the normals would be.
bool sfeClusterConeCulls(vec4 cone, mat4 m, vec3 centre, float radius, bool toward) {
    if (cone.w > 1.0) {
        return false;
    }
    vec3 axis = normalize(mat3(m) * cone.xyz) * (toward ? -1.0 : 1.0);
    if (params.coneEye.w != 0.0) {
        return dot(params.coneEye.xyz, axis) >= cone.w;
    }
    vec3 away = centre - params.coneEye.xyz;
    return dot(away, axis) >= cone.w * length(away) + radius;
}

// A copy's bone, the identity for a vertex no bone moves.
mat4 sfeClusterBone(uint boneOffset, uint bone) {
    return bone == kSfeClusterNoBone ? mat4(1.0) : sfeClusterPoses[boneOffset + bone];
}
// What a bone stretches a radius by: its turn's longest column, as sfeClusterStretch takes a transform's.
float sfeClusterBoneStretch(mat4 bone) {
    return max(length(bone[0].xyz), max(length(bone[1].xyz), length(bone[2].xyz)));
}

// The pixels a group's error and what it has lost (x and y, the mesh's units) show as at a sphere of it in the view
// (sfeClusterViewPixels): the sphere placed by the transform, the two and its radius stretched as the mesh is.
float sfeClusterAtDepth(float error, float depth, float stretch) {
    if (error <= 0.0 || error >= kSfeClusterNever) {
        return error <= 0.0 ? 0.0 : kSfeClusterNever;
    }
    return sfeClusterViewPixels(error * stretch, depth, params.eye.w, params.nearPlane, params.lodBias, params.texelsPerMetre);
}
vec2 sfeClusterSpherePixels(vec2 errors, vec4 sphere, mat4 m, float stretch) {
    vec3 centre = (m * vec4(sphere.xyz, 1.0)).xyz;
    float depth = length(centre - params.eye.xyz) - sphere.w * stretch;
    return vec2(sfeClusterAtDepth(errors.x, depth, stretch), sfeClusterAtDepth(errors.y, depth, stretch));
}
// The same of a skinned copy's sphere, placed by the bones of `list`: at the nearest any of them carries it, the two and its
// radius stretched by the most any of them stretches it (ClusterSelect's seen). A group's list holds those of every group
// under it and its sphere theirs, so it is never nearer, nor less stretched, than one under it.
vec2 sfeClusterPosedPixels(vec2 errors, vec4 sphere, uint list, uint boneOffset, mat4 m, float stretch) {
    uint count = sfeClusterSkins[list];
    float depth = kSfeClusterNever;
    float by = stretch;
    for (uint k = 0u; k < count; ++k) {
        mat4 bone = sfeClusterBone(boneOffset, sfeClusterSkins[list + 1u + k]);
        float boneBy = stretch * sfeClusterBoneStretch(bone);
        vec3 centre = (m * (bone * vec4(sphere.xyz, 1.0))).xyz;
        depth = min(depth, length(centre - params.eye.xyz) - sphere.w * boneBy);
        by = max(by, boneBy);
    }
    return vec2(sfeClusterAtDepth(errors.x, depth, by), sfeClusterAtDepth(errors.y, depth, by));
}
// A world sphere round a skinned copy's sphere, for culling: round every place the bones of `list` carry it, and as far again
// as those places spread -- a vertex blended between bones bends round their joint, never further out (ClusterSelect's
// place). One bone carries it as it is.
vec4 sfeClusterPosedSphere(vec4 sphere, uint list, uint boneOffset, mat4 m, float stretch) {
    uint count = sfeClusterSkins[list];
    vec3 sum = vec3(0.0);
    for (uint k = 0u; k < count; ++k) {
        sum += (m * (sfeClusterBone(boneOffset, sfeClusterSkins[list + 1u + k]) * vec4(sphere.xyz, 1.0))).xyz;
    }
    vec3 mean = sum / float(max(count, 1u));
    float reach = 0.0;
    float spread = 0.0;
    for (uint k = 0u; k < count; ++k) {
        mat4 bone = sfeClusterBone(boneOffset, sfeClusterSkins[list + 1u + k]);
        float apart = length((m * (bone * vec4(sphere.xyz, 1.0))).xyz - mean);
        spread = max(spread, apart);
        reach = max(reach, apart + sphere.w * stretch * sfeClusterBoneStretch(bone));
    }
    return vec4(mean, reach + spread);
}

// Whether a world sphere touches the view's frustum (its planes) or any of its spheres.
bool sfeClusterInView(vec3 centre, float radius) {
    if (view.mode == 0u) {
        for (uint i = 0u; i < view.shapeCount; ++i) {
            if (dot(view.shapes[i].xyz, centre) + view.shapes[i].w < -radius) {
                return false;
            }
        }
        return true;
    }
    for (uint i = 0u; i < view.shapeCount; ++i) {
        float reach = radius + view.shapes[i].w;
        vec3 d = centre - view.shapes[i].xyz;
        if (dot(d, d) <= reach * reach) {
            return true;
        }
    }
    return false;
}

// True when the box is certainly behind the pyramid, as gpu_cull.cs's occluded(), by the matrix the pyramid was made by.
bool sfeClusterOccluded(vec3 center, vec3 extents) {
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    float nearest = 1.0;
    for (int c = 0; c < 8; ++c) {
        vec3 corner = center + extents * vec3((c & 1) != 0 ? 1.0 : -1.0, (c & 2) != 0 ? 1.0 : -1.0, (c & 4) != 0 ? 1.0 : -1.0);
        precise vec4 clip = params.occlusionViewProj * vec4(corner, 1.0);
        if (clip.w <= 1e-4) {
            return false;
        }
        precise vec3 ndc = clip.xyz / clip.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        nearest = min(nearest, ndc.z);
    }
    precise float depth = nearest * 0.5 + 0.5;
    if (depth <= 0.0 || params.levels == 0u) {
        return false;
    }
    vec2 size = vec2(params.depthWidth, params.depthHeight);
    ivec2 maxPixel = ivec2(size) - 1;
    ivec2 p0 = clamp(ivec2(floor((lo * 0.5 + 0.5) * size)) - 1, ivec2(0), maxPixel);
    ivec2 p1 = clamp(ivec2(floor((hi * 0.5 + 0.5) * size)) + 1, ivec2(0), maxPixel);
    int span = max(p1.x - p0.x, p1.y - p0.y) + 1;
    int level = clamp(int(ceil(log2(float(span)))) - 2, 0, int(params.levels) - 1);
    uint w = max(params.depthWidth >> 1, 1u);
    uint h = max(params.depthHeight >> 1, 1u);
    for (int l = 0; l < level; ++l) {
        w = max(w >> 1, 1u);
        h = max(h >> 1, 1u);
    }
    uint x0 = min(uint(p0.x) >> uint(level + 1), w - 1u);
    uint x1 = min(uint(p1.x) >> uint(level + 1), w - 1u);
    uint y0 = min(uint(p0.y) >> uint(level + 1), h - 1u);
    uint y1 = min(uint(p1.y) >> uint(level + 1), h - 1u);
    uint offset = params.levelOffsets[level];
    float farthest = 0.0;
    for (uint y = y0; y <= y1; ++y) {
        for (uint x = x0; x <= x1; ++x) {
            farthest = max(farthest, pyramid[offset + y * w + x]);
        }
    }
    return depth > farthest;
}

// A copy of a clustered mesh as its clusters are drawn: its entity, material and group's draw, and for a skinned mesh its
// bones and its mesh's skin words (GpuMesh::clusterSkin).
struct SfeClusterCopy {
    uint entity;
    uint material;
    uint draw;
    uint boneOffset;
    uint skin;
    bool skinned;
};

// A cluster drawn: a slot among the view's visible instances for its record, and its place among its draw's triangles.
void sfeClusterDraw(uint id, SfeCluster cluster, SfeClusterCopy copy) {
    uint slot = atomicAdd(counters.visible, 1u);
    if (slot >= params.visibleCapacity) {
        return;
    }
    uint local = atomicAdd(sfeClusterDrawCounts[2u * copy.draw], cluster.triangleCount);
    visible[params.region + slot] = copy.skinned
        ? VisibleInstance(copy.entity, copy.material, copy.boneOffset, cluster.firstVertex)
        : VisibleInstance(copy.entity, copy.material, cluster.firstVertex, meshes[cluster.mesh].firstVertex);
    sfeClusterPending[slot] = uvec4(id, copy.draw, local, 0u);
}

// What becomes of a cluster the rule draws, at its world sphere: drawn, or in the first phase hidden by the last frame's depth
// kept for the second, or in the second hidden by this frame's left out.
void sfeClusterSeen(uint id, SfeCluster cluster, vec4 seen, SfeClusterCopy copy) {
    if (params.occlusion != 0u && sfeClusterOccluded(seen.xyz, vec3(seen.w))) {
        if (params.phase == 1u) {
            uint at = atomicAdd(counters.deferred, 1u);
            if (at < params.deferredCapacity) {
                sfeClusterDeferred[2u * at] = uvec4(id, copy.entity, copy.material, copy.draw);
                sfeClusterDeferred[2u * at + 1u] = uvec4(copy.boneOffset, copy.skin, copy.skinned ? 1u : 0u, 0u);
            }
        }
        return;
    }
    sfeClusterDraw(id, cluster, copy);
}

// A cluster's world sphere for culling: by the transform, or a skinned copy's by its bones.
vec4 sfeClusterWorldSphere(uint id, SfeCluster cluster, mat4 m, float stretch, SfeClusterCopy copy) {
    if (copy.skinned) {
        return sfeClusterPosedSphere(cluster.bounds, sfeClusterSkins[copy.skin + 4u * id], copy.boneOffset, m, stretch);
    }
    return vec4((m * vec4(cluster.bounds.xyz, 1.0)).xyz, cluster.bounds.w * stretch);
}
#endif
