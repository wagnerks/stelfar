#version 450 core
#include "sfe.glsl"
// What the scene's copies ask of their materials' textures (GpuScene::measureTextureNeed, TextureStreaming): one invocation
// per batch walking its instances, as the cull does, each instance's material given the most pixels a unit of its mesh's UV
// covers on screen and the most a metre covers, seen from the player's camera -- in every direction, not only in view, so
// what turns into view has its levels already; and apart from that, the same of the copies drawn on the last frame (seen),
// which keep theirs while those out of sight give way. Pass 0 empties `need` first, one invocation a word.
layout(local_size_x = 64) in;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

#include "sfe_gpu_meshes.glsl"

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
    uint _pad;
};
layout(SFE_SET(0, 28), std430) readonly buffer Batches {
    Batch batches[];
};

// By the instance's entity: how far from the player's camera across the ground it is drawn (GpuScene::place); 0, or past
// the buffer's end, at any distance. A copy past it is a stand-in's, drawn by another pass that asks nothing of these.
layout(SFE_SET(0, 34), std430) readonly buffer Reach {
    float reachOf[];
};

// Four words a material: the pixels a unit of UV covers and those a metre covers at the nearest of all its copies, then the
// same of its copies seen; each a float's bits (a positive float's bits order as the float does, so atomicMax keeps the
// most).
layout(SFE_SET(0, 40), std430) buffer Need {
    uint need[];
};

// By instance slot, as the cull keeps it (gpu_cull.cs, lastVisible): 1 where the copy was drawn on the last frame, through
// the view's frustum and occlusion, at the level of detail of the batch the slot is in. Read only with step.seenKnown.
layout(SFE_SET(0, 41), std430) readonly buffer Seen {
    uint seenLast[];
};

SFE_PUSH_BLOCK NeedStep {
    vec4 eye;       // xyz the player's camera, w the pixels a metre covers a metre away
    uint batchCount;
    uint words;     // need's: two a material
    uint pass;      // 0 need emptied, 1 measured into
    float nearest;  // the least distance counted, metres
    float lead;     // metres taken off every distance: how near the camera may come before the levels read for it are in
    uint seenKnown; // 1: seenLast says which of this list's copies were seen; 0: every copy counts as seen
    uint _pad1;
    uint _pad2;
} step;

void main() {
    uint id = gl_GlobalInvocationID.x;
    if (step.pass == 0u) {
        if (id < step.words) {
            need[id] = 0u;
        }
        return;
    }
    if (id >= step.batchCount) {
        return;
    }
    Batch batch = batches[id];
    GpuMesh mesh = meshes[batch.mesh];
    // An instance is in a batch of each level of its mesh, all with its material: all of them measured once, by the full
    // level's; one seen by the batch of the level it was drawn at, the one whose slot says so.
    bool full = mesh.lodIndex == 0u;
    if ((!full && step.seenKnown == 0u) || mesh.uvMetres <= 0.0) {
        return;
    }
    vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
    vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;
    for (uint i = 0u; i < batch.instanceCount; ++i) {
        uint slot = batch.firstInstance + i;
        SceneInstance instance = instances[slot];
        if (4u * instance.material + 3u >= step.words) {
            continue;
        }
        bool seen = step.seenKnown == 0u || (slot < uint(seenLast.length()) && seenLast[slot] == 1u);
        if (!full && !seen) {
            continue;
        }
        mat4 m = model[instance.entity];
        if (instance.entity < uint(reachOf.length())) {
            float reach = reachOf[instance.entity];
            vec2 across = m[3].xz - step.eye.xz;
            if (reach > 0.0 && dot(across, across) > reach * reach) {
                continue;
            }
        }
        vec3 center = (m * vec4(meshCenter, 1.0)).xyz;
        vec3 extents = abs(m[0].xyz) * meshExtents.x + abs(m[1].xyz) * meshExtents.y + abs(m[2].xyz) * meshExtents.z;
        if (mesh.skinned != 0u) {
            extents = sfeSkinnedInflated(extents);
        }
        // From its box's nearest point, less the lead, never under the nearest counted.
        float distance = max(length(max(abs(center - step.eye.xyz) - extents, vec3(0.0))) - step.lead, step.nearest);
        float scale = max(length(m[0].xyz), max(length(m[1].xyz), length(m[2].xyz)));
        // TextureStreaming::pixelsPerUv.
        float perMetre = step.eye.w / distance;
        float perUv = perMetre * mesh.uvMetres * scale;
        if (full) {
            atomicMax(need[4u * instance.material], floatBitsToUint(perUv));
            atomicMax(need[4u * instance.material + 1u], floatBitsToUint(perMetre));
        }
        if (seen) {
            atomicMax(need[4u * instance.material + 2u], floatBitsToUint(perUv));
            atomicMax(need[4u * instance.material + 3u], floatBitsToUint(perMetre));
        }
    }
}
