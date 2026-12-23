#version 450 core
#include "sfe.glsl"
#include "sfe_gpu_scene_steps.glsl"
// Glass blends over what is behind it, so it is drawn far to near, and each instance by its two sides apart: its far walls
// are seen from inside and its near ones from outside, and what stands in it is seen between them. So its inner side is
// placed at the far end of its box along the view and its outer one at the near end. Three stages over the same buffers,
// chosen by the push constants:
//   0 key:  cull each instance against the view and write how far along it each of its sides lies
//   1 sort: one compare-exchange step of a bitonic sort, far first, culled sides last
//   2 emit: write the visible records and one draw command per sorted position
layout(local_size_x = 64) in;

#include "sfe_scene.glsl"
#include "sfe_view_cull.glsl"

layout(SFE_SET(0, 29), std430) writeonly buffer Visible {
    SfeInstance visible[];
};

layout(SFE_SET(0, 30), std430) writeonly buffer Commands {
    SfeDrawCommand commands[];
};

struct SortKey {
    float depth;   // larger is farther; culled sides hold kCulled
    uint instance; // its slot, and which side of it (kSfe...Side)
};
layout(SFE_SET(0, 32), std430) buffer Keys {
    SortKey keys[];
};

SFE_PUSH_BLOCK GlassStep {
    SfeGlassStep step;
};

const float kCulled = -3.0e38;

// Far first; ties by the side, inner ones first, and the instance, so the order does not depend on the sort network.
bool before(SortKey a, SortKey b) {
    return a.depth != b.depth ? a.depth > b.depth : a.instance < b.instance;
}

void main() {
    uint i = gl_GlobalInvocationID.x;

    if (step.stage == 0u) {
        if (i >= step.paddedCount) {
            return;
        }
        if (i >= step.count * 2u) {
            keys[i] = SortKey(kCulled, 0xFFFFFFFFu);
            return;
        }
        uint slot = step.base + i / 2u;
        bool inner = (i & 1u) == 0u;
        SfeSceneInstance instance = instances[slot];
        GpuMesh mesh = meshes[instance.mesh];
        mat4 m = model[instance.entity];
        vec3 center;
        vec3 extents;
        sfeCopyWorldBox(mesh, m, instance.boneOffset, center, extents);
        // A closed surface is drawn by its outer side alone, as the opaque ones are.
        bool drawn = sfeViewBoxSeen(center, extents) && !(inner && mesh.oneSided != 0u);
        // Its own box along the view, not the world's round it: a pane standing askew is as thin as it is.
        vec4 forward = vec4(step.forward.xyz, 0.0);
        vec3 along;
        vec3 halfDepth;
        sfeCopyWorldBox(mesh, transpose(mat4(forward, forward, forward, vec4(0.0, 0.0, 0.0, 1.0))) * m, instance.boneOffset, along, halfDepth);
        float depth = along.x + (inner ? halfDepth.x : -halfDepth.x);
        keys[i] = SortKey(drawn ? depth : kCulled, slot | (inner ? kSfeInnerSide : kSfeOuterSide));
        return;
    }

    if (step.stage == 1u) {
        uint l = i ^ step.j;
        if (i >= step.paddedCount || l <= i) {
            return;
        }
        SortKey a = keys[i];
        SortKey b = keys[l];
        bool ascending = (i & step.k) == 0u;
        if (ascending ? before(b, a) : before(a, b)) {
            keys[i] = b;
            keys[l] = a;
        }
        return;
    }

    if (i >= step.count * 2u) {
        return;
    }
    SortKey key = keys[i];
    commands[i] = SfeDrawCommand(0u, 0u, 0u, 0, i);
    if (key.depth == kCulled) {
        return;
    }
    uint side = key.instance & (kSfeInnerSide | kSfeOuterSide);
    SfeSceneInstance instance = instances[key.instance ^ side];
    // Glass is drawn at its full level, its chain held whole as it is asked (gpu_need.cs); till then at the finest held, and
    // not at all while it holds none (MeshStreaming).
    GpuMesh first = meshes[instance.mesh];
    if (first.lodHeld >= first.lodCount) {
        return;
    }
    GpuMesh mesh = meshes[instance.mesh + first.lodHeld];
    visible[i] = SfeInstance(instance.entity, instance.material, instance.boneOffset, side);
    commands[i] = SfeDrawCommand(mesh.indexCount, 1u, mesh.firstIndex, int(mesh.firstVertex), i);
}
