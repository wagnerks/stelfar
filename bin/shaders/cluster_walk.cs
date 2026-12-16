#version 450 core
#include "sfe.glsl"
// The cluster pass's walk (sfe_clusters.glsl): a workgroup a job at a time, as many jobs as the gather gave, each walked
// down its mesh's nodes a tier at a time (ClusterMesh's walk: a node gone into while any cluster under it may be drawn,
// and while it touches the view), the clusters of the leaves reached tried by the rule -- drawn where the group that made
// a cluster passes the rule's budgets and the group that replaces it does not (sfeClusterDrawn), once of every
// part of the mesh. One drawn is left out where it is outside the view, where its one-sided triangles all face away
// from the eye -- in a shadow view all face the light, where a closed caster is drawn by its side away from it -- (its
// cone) and, with occlusion, where the depth pyramid hides it: in the first phase the last frame's, those it hides
// kept for the second, which tries them against this frame's with its own jobs. A skinned mesh's copy in its pose: every
// sphere placed by the bones its part names (sfeClusterPosedPixels, sfeClusterPosedSphere), a cluster's cone turned with
// the one bone that carries it, and none tried where more than one does.
layout(local_size_x = 64) in;
#include "sfe_clusters.glsl"

// The widest tier of a mesh's walk (MeshVaoRegistry::kClusterTier: a mesh with a wider one is drawn whole).
const uint kFrontier = 512u;
shared uint frontier[2][kFrontier];
shared uint frontierCount[2];
shared uint walkJobs;

// A cluster of a leaf reached: drawn by the rule and the view, or not.
void tryCluster(uint id, mat4 m, float stretch, SfeClusterCopy copy, bool cones) {
    SfeCluster cluster = sfeClusters[id];
    // A skinned copy's record of the cluster's bones: its own, its group's, its parent's, whether one bone carries it.
    uvec4 skin = copy.skinned ? uvec4(sfeClusterSkins[copy.skin + 4u * id], sfeClusterSkins[copy.skin + 4u * id + 1u],
        sfeClusterSkins[copy.skin + 4u * id + 2u], sfeClusterSkins[copy.skin + 4u * id + 3u]) : uvec4(0u);
    vec2 selfErrors = vec2(cluster.selfError, cluster.selfLost);
    vec2 parentErrors = vec2(cluster.parentError, cluster.parentLost);
    vec2 self = copy.skinned ? sfeClusterPosedPixels(selfErrors, cluster.lodSelf, skin.y, copy.boneOffset, m, stretch)
        : sfeClusterSpherePixels(selfErrors, cluster.lodSelf, m, stretch);
    vec2 parent = copy.skinned ? sfeClusterPosedPixels(parentErrors, cluster.lodParent, skin.z, copy.boneOffset, m, stretch)
        : sfeClusterSpherePixels(parentErrors, cluster.lodParent, m, stretch);
    if (!sfeClusterDrawn(self.x, self.y, parent.x, parent.y, params.threshold, params.lostThreshold)) {
        return;
    }
    vec4 seen = copy.skinned ? sfeClusterPosedSphere(cluster.bounds, skin.x, copy.boneOffset, m, stretch)
        : vec4((m * vec4(cluster.bounds.xyz, 1.0)).xyz, cluster.bounds.w * stretch);
    if (!sfeViewSphereSeen(seen.xyz, seen.w)) {
        return;
    }
    // Every triangle faces away from the eye, or in a shadow view every one faces the light (sfeClusterConeCulls): a skinned
    // copy's turned with the one bone that carries it, where one does.
    if (cones && (!copy.skinned || skin.w != 0u)) {
        mat4 turn = copy.skinned ? m * sfeClusterBone(copy.boneOffset, sfeClusterSkins[skin.x + 1u]) : m;
        if (sfeClusterConeCulls(cluster.cone, turn, seen.xyz, seen.w, params.cones == 2u)) {
            return;
        }
    }
    sfeClusterSeen(id, cluster, seen, copy);
}

void main() {
    uint local = gl_LocalInvocationID.x;
    // The jobs' count read by one invocation and taken by all past a barrier, as each tier's below: the loops with
    // barriers in them then turn alike in every invocation as far as a compiler can see, which Direct3D 11's asks of them
    // (X3663, X4026) -- read straight from the buffer, the count could differ between invocations for all it knows.
    if (local == 0u) {
        walkJobs = min(counters.jobs, params.jobCapacity);
    }
    barrier();
    uint jobs = walkJobs;
    for (uint j = gl_WorkGroupID.x; j < jobs; j += params.walkGroups) {
        uvec4 job = sfeClusterJobs[2u * j];
        GpuMesh mesh = meshes[job.z];
        SfeClusterCopy copy = SfeClusterCopy(job.x, job.y, job.w, sfeClusterJobs[2u * j + 1u].x, mesh.clusterSkin, mesh.skinned != 0u);
        uint root = mesh.clusterRoot;
        mat4 m = model[copy.entity];
        float stretch = sfeClusterStretch(m);
        bool cones = params.cones != 0u && (sfeClusterDraws[copy.draw].cones & 1u) != 0u;
        // Every invocation is past the last job's last read of its tier's count, the barrier after it, before it is set
        // again here.
        if (local == 0u) {
            frontier[0][0] = root;
            frontierCount[0] = root != 0xFFFFFFFFu ? 1u : 0u;
            frontierCount[1] = 0u;
        }
        barrier();
        uint tier = 0u;
        for (;;) {
            // Every invocation's read of the tier's count before any adds to the next tier's: the one past this barrier
            // reset when this tier was the next.
            uint live = frontierCount[tier];
            barrier();
            if (live == 0u) {
                break;
            }
            uint next = 1u - tier;
            uint count = min(live, kFrontier);
            for (uint i = local; i < count; i += 64u) {
                SfeClusterNode node = sfeClusterNodes[frontier[tier][i]];
                // Every cluster under it replaced by something coarser, or none of it in view: nothing under it is drawn.
                vec2 errors = vec2(node.parentError, node.parentLost);
                vec2 parent = copy.skinned ? sfeClusterPosedPixels(errors, node.lodBounds, node.lodBones, copy.boneOffset, m, stretch)
                    : sfeClusterSpherePixels(errors, node.lodBounds, m, stretch);
                if (!sfeClusterNodeNeeded(parent.x, parent.y, params.threshold, params.lostThreshold)) {
                    continue;
                }
                vec4 seen = copy.skinned ? sfeClusterPosedSphere(node.bounds, node.bones, copy.boneOffset, m, stretch)
                    : vec4((m * vec4(node.bounds.xyz, 1.0)).xyz, node.bounds.w * stretch);
                if (!sfeViewSphereSeen(seen.xyz, seen.w)) {
                    continue;
                }
                if (node.leaf != 0u) {
                    for (uint c = 0u; c < node.count; ++c) {
                        tryCluster(node.first + c, m, stretch, copy, cones);
                    }
                }
                else {
                    uint at = atomicAdd(frontierCount[next], node.count);
                    for (uint c = 0u; c < node.count && at + c < kFrontier; ++c) {
                        frontier[next][at + c] = node.first + c;
                    }
                }
            }
            barrier();
            if (local == 0u) {
                frontierCount[tier] = 0u;
            }
            tier = next;
        }
    }

    // The second phase: the first's clusters hidden by the last frame's depth, against this frame's, an invocation each.
    if (params.phase == 2u) {
        uint deferred = min(counters.deferred, params.deferredCapacity);
        uint stride = params.walkGroups * 64u;
        for (uint d = gl_GlobalInvocationID.x; d < deferred; d += stride) {
            uvec4 kept = sfeClusterDeferred[2u * d];
            uvec4 bones = sfeClusterDeferred[2u * d + 1u];
            SfeClusterCopy copy = SfeClusterCopy(kept.y, kept.z, kept.w, bones.x, bones.y, bones.z != 0u);
            SfeCluster cluster = sfeClusters[kept.x];
            mat4 m = model[copy.entity];
            vec4 seen = sfeClusterWorldSphere(kept.x, cluster, m, sfeClusterStretch(m), copy);
            if (!sfeViewOccluded(params.occlusionViewProj, seen.xyz, vec3(seen.w))) {
                sfeClusterDraw(kept.x, cluster, copy);
            }
        }
    }
}
