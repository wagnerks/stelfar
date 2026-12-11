#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
#define SFE_WIND_TREES_ONLY
#include "sfe_wind.glsl"
// The pose of each thing ScatterPass draws this frame, once for each place it has in scatter_cull.cs's lists: what of it
// is its own and the same for every vertex of it -- where it stands, how big it is drawn, its turn, the wind's lean on
// it now and the frame before, its colour, and what the application's hook (sfeUserScatterPose) makes of it -- for each
// vertex to read (scatter.vs), into the G-buffer and into the shadow cascades alike.
layout(local_size_x = 64) in;

layout(SFE_SET(0, 1), std430) readonly buffer ScatterModels {
    SfeScatterModel models[];
};
layout(SFE_SET(0, 21), std430) readonly buffer ScatterSorted {
    SfeScatterPlaced sorted[];
};
layout(SFE_SET(0, 29), std430) writeonly buffer ScatterPoses {
    SfeScatterPose poses[];
};
// scatter_cull.cs's lists: how many places they fill all told at the word count.x.
layout(SFE_SET(0, 30), std430) readonly buffer ScatterLists {
    uint lists[];
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

SFE_PUSH_BLOCK ScatterPoseStep {
    uvec4 count; // x the word of `lists` that holds how many places there are
} posing;

#include "sfe_user_scatter_pose.glsl"

// The wind's lean on a thing at `root`, a metre up, as the trees' gusts sway it; a point `height` up leans by it times
// height squared.
vec2 windLean(vec2 root, vec4 wind, float phase) {
    float gust = sfeWindGust(root, wind);
    return wind.xz * wind.y * (gust * 0.9 + 0.3 * sin(wind.w * 2.4 + phase)) * 1.6;
}

void main() {
    uint total = lists[posing.count.x];
    uint stride = gl_NumWorkGroups.x * gl_WorkGroupSize.x;
    for (uint i = gl_GlobalInvocationID.x; i < total; i += stride) {
        SfeScatterPlaced placed = sorted[i];
        // A far one on the skyline (ScatterPass's) has its lot below 0.
        placed.more.z = abs(placed.more.z);
        SfeScatterModel model = models[floatBitsToUint(placed.more.w) & 0xffffu];
        SfeScatterThing thing = sfeScatterThingOf(placed, model);
        // Its zone shown in colour (Scatter/zones): ten times it added to its shade.
        float zone = floor(thing.shade / 10.0);
        thing.shade -= zone * 10.0;
        SfeScatterPose pose;
        pose.rootScale = placed.posScale;
        pose.turn = vec4(cos(thing.yaw), sin(thing.yaw), cos(thing.phase), sin(thing.phase));
        float sway = model.seen.w;
        pose.lean = vec4(windLean(thing.root.xz, matrices.wind, thing.phase), windLean(thing.root.xz, matrices.windBefore, thing.phase)) * sway;
        pose.look = vec4(vec3(thing.shade), zone);
        pose.user[0] = vec4(0.0);
        pose.user[1] = vec4(0.0);
        sfeUserScatterPose(pose, thing);
        poses[i] = pose;
    }
}
