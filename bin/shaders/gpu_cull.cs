#version 450 core
#include "sfe.glsl"
// One invocation per batch (all instances of one mesh in one draw group). It walks its own instances
// in order and packs the visible ones at the start of its range, so no two invocations share a write.
layout(local_size_x = 16) in;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

#include "sfe_gpu_meshes.glsl"
#include "sfe_lod.glsl"
#include "sfe_batch_kind.glsl"
#include "sfe_patch_host.glsl"
#include "sfe_view_cull.glsl"

struct SceneInstance {
    uint entity;
    uint mesh;
    uint material;
    uint boneOffset;
};
layout(SFE_SET(0, 27), std430) readonly buffer Instances {
    SceneInstance instances[];
};

struct Batch {
    uint firstInstance;
    uint instanceCount;
    uint mesh;
    uint kind; // what it is: kSfeBatch* (sfe_batch_kind.glsl, renderModule/BatchKind.h)
};
layout(SFE_SET(0, 28), std430) readonly buffer Batches {
    Batch batches[];
};

struct VisibleInstance {
    uint entity;
    uint material;
    uint boneOffset;
    uint _pad;
};
layout(SFE_SET(0, 29), std430) writeonly buffer Visible {
    VisibleInstance visible[];
};

struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
layout(SFE_SET(0, 30), std430) writeonly buffer Commands {
    DrawCommand commands[];
};

// Least x and y, most x and y of the pixels the visible instances cover, in the screen's pixels from its uv's origin (uv =
// ndc * 0.5 + 0.5, times the size); the application starts it with least past most.
layout(SFE_SET(0, 39), std430) buffer ScreenBox {
    uint screenBox[4];
};

// By the instance's entity: how far from the player's camera (lodOrigin) across the ground, x and z alone, from its
// transform's origin it is drawn; 0, or past the buffer's end, at any distance (GpuScene::place: a copy past it is a
// stand-in's, drawn by the same rule elsewhere, so exactly one of the two is drawn).
layout(SFE_SET(0, 34), std430) readonly buffer Reach {
    float reachOf[];
};

// Per instance slot: 1 when it passed the occlusion test last frame. A slot that changed owner can hold
// anything, which only decides the phase it is drawn in.
layout(SFE_SET(0, 32), std430) buffer LastVisible {
    uint lastVisible[];
};

// A skinned mesh with pose bounds (skinned = 2 + slot) reads them from the matrix `slot + 1` before its bones:
// column 0 xyz the minimum, column 1 the maximum, and a minimum above the maximum when nothing wrote them yet.
layout(SFE_SET(0, 2), std430) readonly buffer bonesMatrices {
    mat4 bones[];
};

// Without pose bounds, skinned bounds are inflated (sfeSkinnedInflated).

// The box's pixels grown into screenBox; a box reaching behind the eye covers the whole screen.
void coverScreen(vec3 center, vec3 extents) {
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    for (int c = 0; c < 8; ++c) {
        vec3 corner = center + extents * vec3((c & 1) != 0 ? 1.0 : -1.0, (c & 2) != 0 ? 1.0 : -1.0, (c & 4) != 0 ? 1.0 : -1.0);
        vec4 clip = view.viewProj * vec4(corner, 1.0);
        if (clip.w <= 1e-4) {
            lo = vec2(-1.0);
            hi = vec2(1.0);
            break;
        }
        lo = min(lo, clip.xy / clip.w);
        hi = max(hi, clip.xy / clip.w);
    }
    vec2 size = vec2(view.screenWidth, view.screenHeight);
    uvec2 least = uvec2(floor((clamp(lo, -1.0, 1.0) * 0.5 + 0.5) * size));
    uvec2 most = uvec2(ceil((clamp(hi, -1.0, 1.0) * 0.5 + 0.5) * size));
    atomicMin(screenBox[0], least.x);
    atomicMin(screenBox[1], least.y);
    atomicMax(screenBox[2], most.x);
    atomicMax(screenBox[3], most.y);
}

// A batch's instances (GpuScene::kMaxBatchInstances at most, but the glass's) given to its draw nearest the player's
// camera first, so the near ones hide the far before these are shaded: kept here, ordered, then written.
#define SFE_SORTED_MOST 16u
VisibleInstance sortedOut[SFE_SORTED_MOST];
float sortedKey[SFE_SORTED_MOST];

void main() {
    uint b = gl_GlobalInvocationID.x;
    if (b >= view.batchCount) {
        return;
    }
    Batch batch = batches[b];
    // A bin of the scene's tree (SceneCopies) or a clustered group's draw: its command is the tree's walk's
    // (scene_bins.cs) or the cluster pass's (cluster_draws.cs), which run after this and write it again; none drawn where
    // none does.
    if (batch.kind == kSfeBatchTreeBin || batch.kind == kSfeBatchClusterDraw) {
        commands[view.occlusion == 2u ? view.batchCount + b : b] = DrawCommand(0u, 0u, 0u, 0, 0u);
        return;
    }
    GpuMesh mesh = meshes[batch.mesh];
    vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
    vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;

    uint count = 0u;
    bool sorts = batch.instanceCount <= SFE_SORTED_MOST;
    for (uint i = 0u; i < batch.instanceCount; ++i) {
        uint slot = batch.firstInstance + i;
        SceneInstance instance = instances[slot];
        mat4 m = model[instance.entity];
        vec3 localCenter = meshCenter;
        vec3 localExtents = meshExtents;
        bool inflate = mesh.skinned != 0u;
        if (mesh.skinned >= 2u && instance.boneOffset >= mesh.skinned - 1u) {
            mat4 pose = bones[instance.boneOffset - (mesh.skinned - 1u)];
            if (pose[0].x <= pose[1].x) {
                localCenter = (pose[0].xyz + pose[1].xyz) * 0.5;
                localExtents = (pose[1].xyz - pose[0].xyz) * 0.5;
                inflate = false;
            }
        }
        vec3 center = (m * vec4(localCenter, 1.0)).xyz;
        vec3 extents = abs(m[0].xyz) * localExtents.x + abs(m[1].xyz) * localExtents.y + abs(m[2].xyz) * localExtents.z;
        if (inflate) {
            extents = sfeSkinnedInflated(extents);
        }
        // The mesh table holds one entry per level and the scene registers the instance once under each, so
        // every batch is asked whether this instance belongs to it at this distance and exactly one says yes.
        // Seen by the view, in its reach, in a shadow map no smaller than a texel or so, and on the camera's views no speck
        // across seen from its nearest point (it would cost its whole mesh's vertices for a pixel or two): the tests every
        // cull takes (sfe_view_cull.glsl).
        float radius = length(extents);
        bool draw = sfeViewBoxSeen(center, extents) && sfeViewLargeEnough(radius) && sfeViewSeenAcross(radius, center, extents);
        if (instance.entity < uint(reachOf.length())) {
            draw = draw && sfeViewInReach(m[3].xyz, reachOf[instance.entity]);
        }
        // A clustered group's copy is drawn at the mesh's own level: its clusters pick their detail (cluster_walk.cs).
        if (mesh.lodCount > 1u && batch.kind != kSfeBatchClustered) {
            float distance = max(length(center - view.lodOrigin.xyz), 1e-3);
            // A level is drawn once what it changes is under lodPixels, the player's pixels or a cascade's texels, and
            // what it has lost altogether under lodLostPixels (sfe_lod.glsl, the rule a pass drawing its own instances
            // takes too).
            float allowed = sfeLodAllowed(view.lodPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
            float allowedLost = sfeLodAllowed(view.lodLostPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
            uint level = sfeLodLevel(mesh.lodErrors, mesh.lodLost, mesh.lodCount, allowed, allowedLost);
            // A far ground chunk is still large on screen, but seen nearly edge on its triangles are slivers a pixel
            // or two high, shaded mostly for nothing: past the distance it keeps about half of them.
            if (batch.kind == kSfeBatchGround && distance > view.groundLodDistance) {
                level = min(level + 1u, mesh.lodCount - 1u);
            }
            // The copy the dense patch is drawn over, where it reaches into the patch's square: whole.
            if (sfePatchHostWhole(instance.entity, view.patchHost, view.patchSquare, center, extents, 0.0)) {
                level = 0u;
            }
            // No finer than its chain holds on the device: the finest it has, whole, till the one asked for is there
            // (MeshStreaming); none where it holds none (lodHeld is its levels' count then, which no level's index is).
            level = max(level, mesh.lodHeld);
            draw = draw && level == mesh.lodIndex;
        }
        if (view.occlusion == 1u) {
            draw = draw && lastVisible[slot] == 1u;
        }
        else if (view.occlusion == 2u) {
            bool seen = draw && !sfeViewOccluded(view.viewProj, center, extents);
            // Drawn in the first phase already when it was visible last frame.
            draw = seen && lastVisible[slot] != 1u;
            lastVisible[slot] = seen ? 1u : 0u;
        }
        if (draw) {
            if (view.screenMeasured != 0u) {
                coverScreen(center, extents);
            }
            VisibleInstance shown = VisibleInstance(instance.entity, instance.material, instance.boneOffset, 0u);
            if (sorts) {
                vec3 away = center - view.lodOrigin.xyz;
                float key = dot(away, away);
                uint k = count;
                while (k > 0u && sortedKey[k - 1u] > key) {
                    sortedKey[k] = sortedKey[k - 1u];
                    sortedOut[k] = sortedOut[k - 1u];
                    --k;
                }
                sortedKey[k] = key;
                sortedOut[k] = shown;
            }
            else {
                uint target = view.occlusion == 2u ? batch.firstInstance + batch.instanceCount - 1u - count : batch.firstInstance + count;
                visible[target] = shown;
            }
            ++count;
        }
    }
    if (sorts) {
        // The second phase's draws sit at the batch's end (its command below), in the same order.
        uint first = view.occlusion == 2u ? batch.firstInstance + batch.instanceCount - count : batch.firstInstance;
        for (uint k = 0u; k < count; ++k) {
            visible[first + k] = sortedOut[k];
        }
    }

    if (view.occlusion == 2u) {
        commands[view.batchCount + b] = DrawCommand(mesh.indexCount, count, mesh.firstIndex, int(mesh.firstVertex), batch.firstInstance + batch.instanceCount - count);
    }
    else {
        commands[b] = DrawCommand(mesh.indexCount, count, mesh.firstIndex, int(mesh.firstVertex), batch.firstInstance);
    }
}
