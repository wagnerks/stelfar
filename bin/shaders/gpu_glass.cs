#version 450 core
#include "sfe.glsl"
#include "sfe_gpu_scene_steps.glsl"
// Glass blends over what is behind it, so it is drawn far to near, instance by instance. Three
// stages over the same buffers, chosen by the push constants:
//   0 key:  cull each instance against the view and write its distance along the view direction
//   1 sort: one compare-exchange step of a bitonic sort, far first, culled instances last
//   2 emit: write the visible records and the draw commands, two per sorted position: its inner side, then its outer one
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
    float depth;   // larger is farther; culled instances hold kCulled
    uint instance;
};
layout(SFE_SET(0, 32), std430) buffer Keys {
    SortKey keys[];
};

SFE_PUSH_BLOCK GlassStep {
    SfeGlassStep step;
};

const float kCulled = -3.0e38;

// Far first; ties by instance index, so the order does not depend on the sort network.
bool before(SortKey a, SortKey b) {
    return a.depth != b.depth ? a.depth > b.depth : a.instance < b.instance;
}

void main() {
    uint i = gl_GlobalInvocationID.x;

    if (step.stage == 0u) {
        if (i >= step.paddedCount) {
            return;
        }
        if (i >= step.count) {
            keys[i] = SortKey(kCulled, 0xFFFFFFFFu);
            return;
        }
        SfeSceneInstance instance = instances[step.base + i];
        GpuMesh mesh = meshes[instance.mesh];
        mat4 m = model[instance.entity];
        vec3 center;
        vec3 extents;
        sfeCopyWorldBox(mesh, m, instance.boneOffset, center, extents);
        // The bounds' centre, not the entity origin: submeshes of one entity, and imported glass whose pivot
        // sits at the origin, would all share one depth and fall back to slot order.
        float depth = dot(center - view.lodOrigin.xyz, step.forward.xyz);
        keys[i] = SortKey(sfeViewBoxSeen(center, extents) ? depth : kCulled, step.base + i);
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

    if (i >= step.count) {
        return;
    }
    SortKey key = keys[i];
    uint inner = i * 2u;
    uint outer = inner + 1u;
    commands[inner] = SfeDrawCommand(0u, 0u, 0u, 0, inner);
    commands[outer] = SfeDrawCommand(0u, 0u, 0u, 0, outer);
    if (key.depth == kCulled) {
        return;
    }
    SfeSceneInstance instance = instances[key.instance];
    // Glass is drawn at its full level, its chain held whole as it is asked (gpu_need.cs); till then at the finest held, and
    // not at all while it holds none (MeshStreaming).
    GpuMesh first = meshes[instance.mesh];
    if (first.lodHeld >= first.lodCount) {
        return;
    }
    GpuMesh mesh = meshes[instance.mesh + first.lodHeld];
    // Its far walls are seen from inside and its near ones from outside, so its inner side goes first and its outer one over
    // it: blended in the mesh's own order the far wall came out over the near one here and under it there, in patches. A
    // closed surface by its outer side alone, as the opaque ones are.
    if (first.oneSided == 0u) {
        visible[inner] = SfeInstance(instance.entity, instance.material, instance.boneOffset, kSfeInnerSide);
        commands[inner] = SfeDrawCommand(mesh.indexCount, 1u, mesh.firstIndex, int(mesh.firstVertex), inner);
    }
    visible[outer] = SfeInstance(instance.entity, instance.material, instance.boneOffset, kSfeOuterSide);
    commands[outer] = SfeDrawCommand(mesh.indexCount, 1u, mesh.firstIndex, int(mesh.firstVertex), outer);
}
