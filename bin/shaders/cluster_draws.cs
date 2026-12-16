#version 450 core
#include "sfe.glsl"
// The cluster pass's third step (sfe_clusters.glsl), an invocation a clustered group's draw: the run of the view's indices
// its phase's triangles take, after every run given before (the first phase's too), and its command in its batch's place
// among the culled ones -- as many of them as the view's indices have room for, the rest left out. Its count started again
// for the next phase. The first invocation also writes the expand's dispatch, a workgroup a cluster the phase drew, and
// starts the jobs again: the gather of the next phase counts them from none.
layout(local_size_x = 64) in;
#include "sfe_clusters.glsl"

void main() {
    uint d = gl_GlobalInvocationID.x;
    if (d == 0u) {
        uint first = min(counters.phaseFirst, params.visibleCapacity);
        uint drawn = min(counters.visible, params.visibleCapacity);
        counters.expandArgs[0] = min(drawn - first, 65535u);
        counters.expandArgs[1] = 1u;
        counters.expandArgs[2] = 1u;
        counters.askedJobs = max(counters.askedJobs, counters.jobs);
        counters.jobs = 0u;
    }
    if (d >= params.drawCount) {
        return;
    }
    uint count = sfeClusterDrawCounts[2u * d];
    sfeClusterDrawCounts[2u * d] = 0u;
    uint base = count > 0u ? atomicAdd(counters.triangles, count) : 0u;
    uint room = params.triangleCapacity > base ? params.triangleCapacity - base : 0u;
    uint drawn = min(count, room);
    sfeClusterDrawCounts[2u * d + 1u] = base;
    commands[params.phaseOffset + sfeClusterDraws[d].batch] = SfeDrawCommand(3u * drawn, drawn > 0u ? 1u : 0u, 3u * base, 0, 0u);
}
