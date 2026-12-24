#version 450 core
#include "sfe.glsl"
#include "sfe_gpu_scene_steps.glsl"
// What the scene's copies ask of their materials' textures (TextureStreaming) and of their meshes' levels of detail
// (MeshStreaming), measured by GpuScene::measureNeed: one invocation per batch walking its instances, as the cull does.
// Each instance's material given the most pixels a unit of its mesh's UV covers on screen and the most a metre covers, and
// its mesh's chain the most pixels across a copy of it covers (twice its radius, on the screen sfe_lod.glsl counts by),
// seen from the player's camera -- in every direction, not only in view, so what turns into view has them already; and
// apart from that, the same of the copies drawn on the last frame (seen), which keep theirs while those out of sight give
// way. Pass 0 empties `need` first, one invocation a word.
layout(local_size_x = 64) in;

#include "sfe_scene.glsl"
#include "sfe_scene_cull.glsl"
#include "sfe_patch_host.glsl"

// By the instance's entity: how far from the player's camera across the ground it is drawn (GpuScene::place); 0, or past
// the buffer's end, at any distance. A copy past it is a stand-in's, drawn by another pass that asks nothing of these.
layout(SFE_SET(0, 34), std430) readonly buffer Reach {
    float reachOf[];
};

// Four words a material: the pixels a unit of UV covers and those a metre covers at the nearest of all its copies, then the
// same of its copies seen. From meshBase on, two words a mesh id, a chain's at its full level's: the most pixels across of
// all its copies, then of those seen. Each a float's bits (a positive float's bits order as the float does, so atomicMax
// keeps the most).
layout(SFE_SET(0, 40), std430) buffer Need {
    uint need[];
};

// By instance slot, as the cull keeps it (gpu_cull.cs, lastVisible): 1 where the copy was drawn on the last frame, through
// the view's frustum and occlusion, at the level of detail of the batch the slot is in. Read only with step.seenKnown 1.
layout(SFE_SET(0, 41), std430) readonly buffer Seen {
    uint seenLast[];
};

SFE_PUSH_BLOCK NeedStep {
    SfeNeedStep step;
};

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
    SfeBatch batch = batches[id];
    // An instance is in a batch of each level of its mesh, all with its material: all of them measured once, by the full
    // level's; one seen by the batch of the level it was drawn at, the one whose slot says so.
    bool full = meshes[batch.mesh].lodIndex == 0u;
    if (!full && step.seenKnown != 1u) {
        return;
    }
    for (uint i = 0u; i < batch.instanceCount; ++i) {
        uint slot = batch.firstInstance + i;
        SfeSceneInstance instance = instances[slot];
        bool seen = step.seenKnown == 0u || (step.seenKnown == 1u && slot < uint(seenLast.length()) && seenLast[slot] == 1u);
        if (!full && !seen) {
            continue;
        }
        // By the copy's own mesh, not the batch's: glass is one batch whatever its meshes, as it is sorted together
        // (GpuScene::transparentGroupOf), and by the batch's all but the first one's were left at their coarsest.
        GpuMesh mesh = meshes[instance.mesh];
        bool textures = step.materialWords > 0u && mesh.uvMetres > 0.0;
        uint chain = instance.mesh - mesh.lodIndex;
        bool levels = mesh.lodCount > 1u && 2u * chain + 1u < step.meshWords;
        if (!textures && !levels) {
            continue;
        }
        mat4 m = model[instance.entity];
        // Past its reach and the lead it is not drawn, and asks for nothing: its chain may let go of even its coarsest.
        if (instance.entity < uint(reachOf.length())) {
            float reach = reachOf[instance.entity];
            vec2 across = m[3].xz - step.eye.xz;
            if (reach > 0.0 && dot(across, across) > (reach + step.lead) * (reach + step.lead)) {
                continue;
            }
        }
        // Its box as the cull judges it, a skinned copy's by its pose.
        vec3 center;
        vec3 extents;
        sfeCopyWorldBox(mesh, m, instance.boneOffset, center, extents);
        if (textures && 4u * instance.material + 3u < step.materialWords) {
            // From its box's nearest point, less the lead, never under the nearest counted.
            float distance = max(sfeSceneBoxDistance(center.x, center.y, center.z, extents.x, extents.y, extents.z, step.eye.x, step.eye.y,
                step.eye.z) - step.lead, step.nearest);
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
        if (levels) {
            // From its box's centre, as the cull picks its level (sfeLodAllowed), less the lead.
            float distance = max(length(center - step.eye.xyz) - step.lead, 1e-3);
            // kWholePixels (MeshStreamingPlan.h): its full level whatever its size, even where its coarser levels stray by
            // nothing -- the glass, and the copy the dense patch is drawn over within its square.
            const float kWholePixels = 3.0e38;
            float pixels = step.levelScale < 0.0 ? kWholePixels : 2.0 * length(extents) * step.pixelsPerUnit / distance * step.levelScale;
            if (sfePatchHostWhole(instance.entity, step.patchHost, step.patchSquare, center, extents, step.lead)) {
                pixels = kWholePixels;
            }
            if (full) {
                atomicMax(need[step.meshBase + 2u * chain], floatBitsToUint(pixels));
            }
            if (seen) {
                atomicMax(need[step.meshBase + 2u * chain + 1u], floatBitsToUint(pixels));
            }
        }
    }
}
