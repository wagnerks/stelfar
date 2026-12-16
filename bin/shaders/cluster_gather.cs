#version 450 core
#include "sfe.glsl"
// The cluster pass's first step (sfe_clusters.glsl), a workgroup a batch of the list's clustered groups: the copies its
// command was given by the cull (gpu_cull.cs) or the tree's walk (scene_bins.cs) taken as jobs, and the command left
// drawing nothing, its copies drawn by their clusters. The view's first phase (or its only one) starts the counters the
// phases share; the second starts its slots where the first's ended.
layout(local_size_x = 64) in;
#include "sfe_clusters.glsl"

shared uint jobBase;

void main() {
    uint e = gl_WorkGroupID.x;
    if (e == 0u && gl_LocalInvocationID.x == 0u) {
        if (params.phase != 2u) {
            counters.visible = 0u;
            counters.triangles = 0u;
            counters.deferred = 0u;
            counters.askedJobs = 0u;
        }
        counters.phaseFirst = counters.visible;
    }
    // No return before the barrier: every invocation of the group reaches it, a group past the list's batches or with no
    // copies with nothing to do (Direct3D 11's compiler takes no barrier behind a branch on what was read).
    bool live = e < params.entries;
    SfeClusterBatch entry = live ? sfeClusterBatches[e] : SfeClusterBatch(0u, 0u, 0u, 0u);
    uint at = params.phaseOffset + entry.batch;
    SfeDrawCommand command = SfeDrawCommand(0u, 0u, 0u, 0, 0u);
    if (live) {
        command = commands[at];
    }
    uint count = command.instanceCount;
    if (gl_LocalInvocationID.x == 0u && count != 0u) {
        jobBase = atomicAdd(counters.jobs, count);
        commands[at].instanceCount = 0u;
    }
    barrier();
    uint base = jobBase;
    for (uint k = gl_LocalInvocationID.x; k < count; k += 64u) {
        uint job = base + k;
        if (job >= params.jobCapacity) {
            break;
        }
        SfeInstance copy = visible[command.firstInstance + k];
        sfeClusterJobs[2u * job] = uvec4(copy.entity, copy.material, entry.mesh, entry.draw);
        sfeClusterJobs[2u * job + 1u] = uvec4(copy.boneOffset, 0u, 0u, 0u);
    }
}
