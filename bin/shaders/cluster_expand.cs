#version 450 core
#include "sfe.glsl"
// The cluster pass's last step (sfe_clusters.glsl), a workgroup a cluster the phase drew (as many as the dispatch holds,
// each taking the next after): its triangles' indices written at its place in its draw's run, each the slot of the
// cluster's record among the view's visible instances shifted up by eight over the corner of its vertex list it is
// (sfe_vertex_input.glsl). Those past the view's indices' room are left out, as its draw's command leaves them. The
// workgroups dispatched counted as cluster_draws.cs counts them, not read (a Direct3D indirect dispatch has no count).
layout(local_size_x = 64) in;
#include "sfe_clusters.glsl"

void main() {
    uint first = min(counters.phaseFirst, params.visibleCapacity);
    uint drawn = min(counters.visible, params.visibleCapacity);
    uint stride = max(min(drawn - first, 65535u), 1u);
    for (uint k = gl_WorkGroupID.x; first + k < drawn; k += stride) {
        uint slot = first + k;
        uvec4 pending = sfeClusterPending[slot];
        SfeCluster cluster = sfeClusters[pending.x];
        uint start = sfeClusterDrawCounts[2u * pending.y + 1u] + pending.z;
        uint record = (params.region + slot) << 8u;
        for (uint t = gl_LocalInvocationID.x; t < cluster.triangleCount; t += 64u) {
            uint at = start + t;
            if (at >= params.triangleCapacity) {
                break;
            }
            uint corners = sfeClusterTriangles[cluster.firstTriangle + t];
            sfeClusterIndices[3u * at] = record | (corners & 0xFFu);
            sfeClusterIndices[3u * at + 1u] = record | ((corners >> 8u) & 0xFFu);
            sfeClusterIndices[3u * at + 2u] = record | ((corners >> 16u) & 0xFFu);
        }
    }
}
