#version 450 core
#include "sfe.glsl"
// What the copies in the scene's tree ask of their materials' textures and their meshes' levels (SceneCopies::measureNeed),
// as gpu_need.cs measures the lists' instances: an invocation a slot of the tree's copies, each part of a copy giving its
// material the most pixels a unit of its mesh's UV covers on screen and the most a metre covers, and its mesh's chain the
// most pixels across it covers, seen from the player's camera in every direction; and apart from that the same of the
// copies the G-buffer's view drew by their triangles on its last frame.
layout(local_size_x = 64) in;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

#include "sfe_gpu_meshes.glsl"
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
    for (uint p = 0u; p < shape.partCount; ++p) {
        SfeTreePart part = sfeTreeParts[shape.firstPart + p];
        if (part.binPlain == kSfeTreeNone && part.binNear == kSfeTreeNone) {
            continue;
        }
        GpuMesh mesh = meshes[part.mesh];
        bool textures = mesh.uvMetres > 0.0 && 4u * part.material + 3u < step.words;
        // The part's mesh is its chain's full level.
        bool levels = mesh.lodCount > 1u && 2u * part.mesh + 1u < step.meshWords;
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
            atomicMax(need[step.meshBase + 2u * part.mesh], floatBitsToUint(pixels));
            if (seen) {
                atomicMax(need[step.meshBase + 2u * part.mesh + 1u], floatBitsToUint(pixels));
            }
        }
    }
}
