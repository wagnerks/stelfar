#version 450 core
#include "sfe.glsl"
// The copies of the cells reached (scene_nodes.cs), a workgroup a cell: each taken by the view (SceneTree's rule) is drawn
// as its shape's impostor when that shows within the threshold and is made (sfeImpostorShows), else as its model's voxels
// when a level of them shows within it (SceneAggregates::levelOf), else by its triangles, each part at the level of detail
// its size asks for (gpu_cull.cs's rule) in its bin. A shape whose impostor would show within it is told of in the
// feedback, with the size of place its copy wants (the coarsest whose error shows within it) and the nearest depth a view
// would draw it at: the finest and nearest are made first (SceneImpostors).
//
// With occlusion each phase takes its own, as gpu_cull.cs takes its instances: the first the copies seen last frame by
// their triangles; the second the rest that pass the depth pyramid, and every copy's being seen kept for the next frame.
// Impostors and voxels are drawn in the second phase only, against the pyramid of what the first drew.
layout(local_size_x = 64) in;
#include "sfe_scene_walk.glsl"

void main() {
    uint r = gl_WorkGroupID.x;
    if (r >= counters.copiesArgs[0]) {
        return;
    }
    SfeTreeNode node = sfeTreeNodes[sfeTreeReached[r]];
    for (uint i = gl_LocalInvocationID.x; i < node.itemCount; i += 64u) {
        SfeTreeItem item = sfeTreeItems[node.firstItem + i];
        if (!sfeTreeItemTaken(item)) {
            continue;
        }
        uint object = item.object;
        // The first phase draws only what was seen by its triangles last frame: the rest is not looked at here at all (the
        // second phase tells the impostors wanted of every copy, these too).
        if (view.occlusion == 1u && lastSeen[object] != 1u) {
            continue;
        }
        uint shapeIndex = sfeTreeShapeOf(object);
        if (shapeIndex == kSfeTreeNone) {
            continue;
        }
        SfeTreeShape shape = sfeTreeShapes[shapeIndex];
        mat4 m = model[object];
        vec3 c = (item.lo + item.hi) * 0.5;
        vec3 e = (item.hi - item.lo) * 0.5;
        float depth = sfeTreeDepth(item.lo, item.hi);
        float stretch = max(length(m[0].xyz), max(length(m[1].xyz), length(m[2].xyz)));

        // Its impostor, where its finest shows within the threshold: wanted made at the size of place its copy wants, and
        // drawn where the one made shows within it. A view of the picture's tells too the coarsest size whose texel is no
        // wider than a pixel of the picture (the finest, if none), never coarser than the one wanted: the atlas's room left
        // over goes there, so what it can hold shows as sharp as the triangles would (SceneImpostors' share). A flat view's
        // texel is no pixel of the picture: it tells none. With occlusion only the second phase tells, of every copy: told
        // by the first too, the copies seen last frame were counted twice, and as that flickered from frame to frame so did
        // the shares, and the atlas made its impostors again and again on a view standing still.
        bool asImpostor = false;
        if (walk.voxels != 0u && walk.impostors != 0u && shapeIndex < walk.shapeCount) {
            SfeTreeImpostor impostor = sfeTreeImpostors[shapeIndex];
            if (impostor.best > 0.0 && sfeImpostorShows(sfeTreePixels(impostor.best * stretch, depth), walk.threshold)) {
                uint size = 0u;
                for (uint s = kSfeImpostorSizes - 1u; s > 0u; --s) {
                    if (sfeImpostorShows(sfeTreePixels(sfeImpostorErrorAt(impostor.best, impostor.radius, s) * stretch, depth), walk.threshold)) {
                        size = s;
                        break;
                    }
                }
                uint sharp = 0u;
                for (uint s = size; s > 0u; --s) {
                    if (sfeTreePixels(sfeImpostorTexelError(impostor.radius, s) * stretch, depth) <= walk.sharp) {
                        sharp = s;
                        break;
                    }
                }
                float told = walk.perspective != 0u ? max(depth, 0.0) : kSfeTreeFlatWanted;
                if (view.occlusion != 1u) {
                    atomicMin(feedback.entries[sfeTreeShapeWord(shapeIndex)], sfeImpostorWanted(size, floatBitsToUint(told)));
                    atomicAdd(feedback.entries[sfeTreeShapeCount(shapeIndex, size)], 1u);
                    if (walk.perspective != 0u) {
                        atomicAdd(feedback.entries[sfeTreeShapeSharpCount(shapeIndex, sharp)], 1u);
                    }
                }
                asImpostor = impostor.layer != kSfeTreeNone && impostor.error > 0.0
                    && sfeImpostorShows(sfeTreePixels(impostor.error * stretch, depth), walk.threshold);
            }
        }
        // Else the level of its model's voxels it is drawn at, if one shows within the threshold.
        uint level = kSfeTreeNone;
        if (!asImpostor && walk.voxels != 0u && shape.model != kSfeTreeNone) {
            SfeTreeModel voxels = sfeTreeModels[shape.model];
            if (voxels.levelCount > 0u) {
                uint alone = min(voxels.alone, voxels.levelCount - 1u);
                float pixels = sfeTreePixels(sfeTreeLevels[voxels.firstLevel + alone].edge * stretch, depth);
                uint drawn = alone + sfeVoxelLevel(pixels, walk.threshold, voxels.levelCount - alone);
                if (drawn < voxels.levelCount) {
                    level = voxels.firstLevel + drawn;
                }
            }
        }
        // A part's chain holding none of its levels (MeshStreaming: the copies asked for none, showing as their voxels, or it
        // is yet to take its coarsest back): drawn by its far form whatever its size -- its impostor where one is made, else
        // its voxels at the finest drawn alone --, and with neither not drawn till the chain holds its coarsest again.
        if (!asImpostor && level == kSfeTreeNone) {
            bool bare = false;
            for (uint p = 0u; p < shape.partCount && !bare; ++p) {
                SfeTreePart part = sfeTreeParts[shape.firstPart + p];
                GpuMesh mesh = meshes[part.mesh];
                bare = (part.binPlain != kSfeTreeNone || part.binNear != kSfeTreeNone || part.binShadow != kSfeTreeNone)
                    && mesh.lodCount > 1u && mesh.lodHeld >= mesh.lodCount;
            }
            if (bare) {
                if (walk.voxels != 0u && walk.impostors != 0u && shapeIndex < walk.shapeCount
                    && sfeTreeImpostors[shapeIndex].layer != kSfeTreeNone && sfeTreeImpostors[shapeIndex].error > 0.0) {
                    asImpostor = true;
                }
                else if (walk.voxels != 0u && shape.model != kSfeTreeNone && sfeTreeModels[shape.model].levelCount > 0u) {
                    SfeTreeModel voxels = sfeTreeModels[shape.model];
                    level = voxels.firstLevel + min(voxels.alone, voxels.levelCount - 1u);
                }
                else {
                    if (view.occlusion == 2u) {
                        lastSeen[object] = 0u;
                    }
                    continue;
                }
            }
        }
        bool asVoxels = level != kSfeTreeNone;
        bool far_ = asVoxels || asImpostor;
        if (view.occlusion == 1u) {
            if (far_ || lastSeen[object] != 1u) {
                continue;
            }
        }
        else if (view.occlusion == 2u) {
            bool seen = !sfeViewOccluded(view.viewProj, c, e + (far_ ? vec3(kSfeTreeSwayReach) : vec3(0.0)));
            bool drawnFirst = lastSeen[object] == 1u;
            lastSeen[object] = seen && !far_ ? 1u : 0u;
            if (!seen || (!far_ && drawnFirst)) {
                continue;
            }
        }
        if (asImpostor) {
            uvec2 entry = uvec2(object, shapeIndex | (walk.show != 0u ? kSfeTreeShown : 0u));
            if (sfeTreeWorded(object)) {
                uint at = atomicAdd(counters.impostorsWorded, 1u);
                if (at < walk.impostorWordedCapacity) {
                    sfeTreeImpostorItems[walk.impostorCapacity + at] = entry;
                }
            }
            else {
                uint at = atomicAdd(counters.impostors, 1u);
                if (at < walk.impostorCapacity) {
                    sfeTreeImpostorItems[at] = entry;
                }
            }
            continue;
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
            // A clustered group's: the mesh's first level, its clusters as fine as the copy's size asks (cluster_walk.cs).
            bool clustered = (bin & kSfeTreeClusteredBin) != 0u;
            bin &= ~kSfeTreeClusteredBin;
            GpuMesh mesh = meshes[part.mesh];
            vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
            vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;
            vec3 center = (m * vec4(meshCenter, 1.0)).xyz;
            vec3 extents = abs(m[0].xyz) * meshExtents.x + abs(m[1].xyz) * meshExtents.y + abs(m[2].xyz) * meshExtents.z;
            if (!sfeViewBoxSeen(center, extents)) {
                continue;
            }
            float radius = length(extents);
            if (view.texelsPerMetre > 0.0 && radius * view.texelsPerMetre < view.minTexels) {
                continue;
            }
            uint lod = 0u;
            if (part.lodCount > 1u && !clustered) {
                float distance = max(length(center - view.lodOrigin.xyz), 1e-3);
                float allowed = sfeLodAllowed(view.lodPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
                float allowedLost = sfeLodAllowed(view.lodLostPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
                lod = min(sfeLodLevel(mesh.lodErrors, mesh.lodLost, mesh.lodCount, allowed, allowedLost), part.lodCount - 1u);
                // No finer than its chain holds on the device (MeshStreaming).
                lod = max(lod, min(mesh.lodHeld, part.lodCount - 1u));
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
