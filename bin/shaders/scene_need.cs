#version 450 core
#include "sfe.glsl"
// What the copies in the scene's tree ask of their materials' textures and their meshes' levels (SceneCopies::measureNeed),
// as gpu_need.cs measures the lists' instances: an invocation a slot of the tree's copies, each part of a copy giving its
// material the most pixels a unit of its mesh's UV covers on screen and the most a metre covers, and its mesh's chain the
// most pixels across it covers, seen from the player's camera in every direction; and apart from that the same of the
// copies the G-buffer's view drew by their triangles on its last frame. A copy that shows as its model's voxels wherever
// the camera stands within the lead and whichever way it looks asks for no level: the walk never draws its triangles
// (scene_copies.cs), and its chain may let go of even its coarsest (MeshStreaming).
layout(local_size_x = 64) in;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

#include "sfe_gpu_meshes.glsl"
#include "sfe_cluster_lod.glsl"
#include "sfe_scene_tree.glsl"

layout(SFE_SET(0, 41), std430) readonly buffer TreeItems {
    SfeTreeItem sfeTreeItems[];
};
// By object, the G-buffer's walk's (sfe_scene_walk.glsl): 1 where the copy was drawn by its triangles on its last frame.
layout(SFE_SET(0, 60), std430) readonly buffer TreeLastSeen {
    uint lastSeen[];
};
// gpu_need.cs's: four words a material, then from meshBase two a mesh id, each a float's bits.
layout(SFE_SET(0, 65), std430) buffer Need {
    uint need[];
};

SFE_PUSH_BLOCK SceneNeedStep {
    vec4 eye;       // xyz the player's camera, w the pixels a metre covers a metre away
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
} step;

void main() {
    uint slot = gl_GlobalInvocationID.x;
    if (slot >= step.itemCount) {
        return;
    }
    SfeTreeItem item = sfeTreeItems[slot];
    if (item.object == kSfeTreeNone) {
        return;
    }
    uint object = item.object;
    uint shapeIndex = sfeTreeShapeOf(object);
    if (shapeIndex == kSfeTreeNone) {
        return;
    }
    SfeTreeShape shape = sfeTreeShapes[shapeIndex];
    bool seen = step.seenKnown == 0u || (object < uint(lastSeen.length()) && lastSeen[object] == 1u);
    mat4 m = model[object];
    float scale = max(length(m[0].xyz), max(length(m[1].xyz), length(m[2].xyz)));
    // As the walk tells it drawn as its voxels (scene_copies.cs: the finest level drawn alone shows within the threshold at
    // the box's nearest depth along the view), at the least depth any view seeing it may have from any eye within the
    // lead: a point of the box on the screen lies at least its distance times the screen corner's cosine deep, and the
    // box's nearest point is less deep than that by no more than its size twice over.
    bool far_ = false;
    if (step.voxelThreshold > 0.0 && shape.model != kSfeTreeNone) {
        SfeTreeModel voxels = sfeTreeModels[shape.model];
        if (voxels.levelCount > 0u) {
            vec3 c = (item.lo + item.hi) * 0.5;
            float size = length(item.hi - item.lo) * 0.5;
            float depth = (length(c - step.eye.xyz) - step.lead - size) * step.cornerCos - 2.0 * size;
            uint alone = min(voxels.alone, voxels.levelCount - 1u);
            float pixels = sfeClusterPixels(sfeTreeLevels[voxels.firstLevel + alone].edge * scale, depth, step.pixelsPerUnit, 1u,
                                            step.nearPlane);
            far_ = pixels <= step.voxelThreshold;
        }
    }
    for (uint p = 0u; p < shape.partCount; ++p) {
        SfeTreePart part = sfeTreeParts[shape.firstPart + p];
        // Every part the walk draws by any of its bins asks, as scene_copies.cs counts a copy bare by all of them: the
        // G-buffer's its textures and levels, a caster's its levels as the shadow views pick them -- and none of its textures,
        // as the shadow list asks none (GpuScene::measureNeed). A part only the shadows draw asks so too.
        bool drawn = part.binPlain != kSfeTreeNone || part.binNear != kSfeTreeNone;
        bool casts = part.binShadow != kSfeTreeNone;
        if (!drawn && !casts) {
            continue;
        }
        GpuMesh mesh = meshes[part.mesh];
        bool textures = drawn && mesh.uvMetres > 0.0 && 4u * part.material + 3u < step.words;
        // The part's mesh is its chain's full level.
        bool levels = !far_ && mesh.lodCount > 1u && 2u * part.mesh + 1u < step.meshWords;
        if (!textures && !levels) {
            continue;
        }
        vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
        vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;
        vec3 center = (m * vec4(meshCenter, 1.0)).xyz;
        vec3 extents = abs(m[0].xyz) * meshExtents.x + abs(m[1].xyz) * meshExtents.y + abs(m[2].xyz) * meshExtents.z;
        if (textures) {
            // From its box's nearest point, less the lead, never under the nearest counted (TextureStreaming::pixelsPerUv).
            float distance = max(length(max(abs(center - step.eye.xyz) - extents, vec3(0.0))) - step.lead, step.nearest);
            float perMetre = step.eye.w / distance;
            float perUv = perMetre * mesh.uvMetres * scale;
            atomicMax(need[4u * part.material], floatBitsToUint(perUv));
            atomicMax(need[4u * part.material + 1u], floatBitsToUint(perMetre));
            if (seen) {
                atomicMax(need[4u * part.material + 2u], floatBitsToUint(perUv));
                atomicMax(need[4u * part.material + 3u], floatBitsToUint(perMetre));
            }
        }
        if (levels) {
            // From its box's centre, as the walk picks its level (sfeLodAllowed), less the lead.
            float distance = max(length(center - step.eye.xyz) - step.lead, 1e-3);
            float pixels = 2.0 * length(extents) * step.pixelsPerUnit / distance;
            // Whichever of the camera's and the shadows' asks the finer level; seen only as the camera draws it, as the
            // shadow list's copies never are.
            float all = max(drawn ? pixels : 0.0, casts ? pixels * step.shadowScale : 0.0);
            atomicMax(need[step.meshBase + 2u * part.mesh], floatBitsToUint(all));
            if (seen && drawn) {
                atomicMax(need[step.meshBase + 2u * part.mesh + 1u], floatBitsToUint(pixels));
            }
        }
    }
}
