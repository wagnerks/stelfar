#version 450 core
#include "sfe.glsl"
// The copies of the cells reached (scene_nodes.cs), a workgroup a cell: each taken by the view (SceneTree's rule) is drawn
// as its model's voxels when a level of them shows within the threshold (SceneAggregates::levelOf), else by its triangles,
// each part at the level of detail its size asks for (gpu_cull.cs's rule) in its bin.
//
// With occlusion each phase takes its own, as gpu_cull.cs takes its instances: the first the copies seen last frame by
// their triangles; the second the rest that pass the depth pyramid, and every copy's being seen kept for the next frame.
// Voxels are drawn in the second phase only, against the pyramid of what the first drew.
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint r = gl_WorkGroupID.x;
    if (r >= counters.reached) {
        return;
    }
    SfeTreeNode node = sfeTreeNodes[sfeTreeReached[r]];
    for (uint i = gl_LocalInvocationID.x; i < node.itemCount; i += 64u) {
        SfeTreeItem item = sfeTreeItems[node.firstItem + i];
        if (!sfeTreeItemTaken(item)) {
            continue;
        }
        uint object = item.object;
        uint shapeIndex = sfeTreeShapeOf(object);
        if (shapeIndex == kSfeTreeNone) {
            continue;
        }
        SfeTreeShape shape = sfeTreeShapes[shapeIndex];
        mat4 m = model[object];
        vec3 c = (item.lo + item.hi) * 0.5;
        vec3 e = (item.hi - item.lo) * 0.5;

        // The level of its model's voxels it is drawn at, if one shows within the threshold.
        uint level = kSfeTreeNone;
        if (walk.voxels != 0u && shape.model != kSfeTreeNone) {
            SfeTreeModel voxels = sfeTreeModels[shape.model];
            if (voxels.levelCount > 0u) {
                uint alone = min(voxels.alone, voxels.levelCount - 1u);
                float stretch = max(length(m[0].xyz), max(length(m[1].xyz), length(m[2].xyz)));
                float pixels = sfeTreePixels(sfeTreeLevels[voxels.firstLevel + alone].edge * stretch, sfeTreeDepth(item.lo, item.hi));
                uint drawn = alone + sfeVoxelLevel(pixels, walk.threshold, voxels.levelCount - alone);
                if (drawn < voxels.levelCount) {
                    level = voxels.firstLevel + drawn;
                }
            }
        }
        bool asVoxels = level != kSfeTreeNone;
        if (view.occlusion == 1u) {
            if (asVoxels || lastSeen[object] != 1u) {
                continue;
            }
        }
        else if (view.occlusion == 2u) {
            bool seen = !sfeTreeOccluded(c, e + (asVoxels ? vec3(kSfeTreeSwayReach) : vec3(0.0)));
            bool drawnFirst = lastSeen[object] == 1u;
            lastSeen[object] = seen && !asVoxels ? 1u : 0u;
            if (!seen || (!asVoxels && drawnFirst)) {
                continue;
            }
        }
        if (asVoxels) {
            uint at = atomicAdd(counters.voxelItems, 1u);
            if (at < walk.itemCapacity) {
                sfeTreeVoxelItems[at] = uvec4(kSfeTreeItemCopy, object, level, 0u);
            }
            continue;
        }

        // By its triangles: the G-buffer's near the camera by the groups that keep the near fade (GpuScene::nearFadeEntities'
        // reach), the rest by those without; a copy with words of its own by the groups that read them.
        vec3 out_ = max(abs(walk.camera.xyz - c) - e, vec3(0.0));
        bool near = walk.camera.w > 0.0 && dot(out_, out_) <= walk.camera.w * walk.camera.w;
        bool worded = sfeTreeWorded(object);
        for (uint p = 0u; p < shape.partCount; ++p) {
            SfeTreePart part = sfeTreeParts[shape.firstPart + p];
            uint bin = part.binShadow;
            if (walk.nearBins != 0u) {
                uint plain = near ? part.binNear : part.binPlain;
                uint words = near ? part.binNearWorded : part.binPlainWorded;
                bin = worded && words != kSfeTreeNone ? words : plain;
            }
            if (bin == kSfeTreeNone) {
                continue;
            }
            GpuMesh mesh = meshes[part.mesh];
            vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
            vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;
            vec3 center = (m * vec4(meshCenter, 1.0)).xyz;
            vec3 extents = abs(m[0].xyz) * meshExtents.x + abs(m[1].xyz) * meshExtents.y + abs(m[2].xyz) * meshExtents.z;
            if (!sfeTreeSeen(center, extents)) {
                continue;
            }
            float radius = length(extents);
            if (view.texelsPerMetre > 0.0 && radius * view.texelsPerMetre < view.minTexels) {
                continue;
            }
            uint lod = 0u;
            if (part.lodCount > 1u) {
                float distance = max(length(center - view.lodOrigin.xyz), 1e-3);
                float allowed = sfeLodAllowed(view.lodPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
                float allowedLost = sfeLodAllowed(view.lodLostPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
                lod = min(sfeLodLevel(mesh.lodErrors, mesh.lodLost, mesh.lodCount, allowed, allowedLost), part.lodCount - 1u);
            }
            uint at = atomicAdd(counters.pending, 1u);
            if (at >= walk.pendingCapacity) {
                continue;
            }
            uint local = atomicAdd(sfeTreeBinCounts[2u * (bin + lod)], 1u);
            sfeTreePending[at] = uvec4(bin + lod, local, object, part.material);
        }
    }
}
