#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
// A thing ScatterPass draws (Render::Scatter): a model's shape placed, turned and scaled by its pose (scatter_pose.cs),
// moved as the application's hook says (sfeUserScatterVertex), and bending in the gusts the trees sway in -- more the
// higher up it is, by its kind's sway (0 for one that stands still in the wind: a moss cushion, a lily pad). Into the
// G-buffer, or into a shadow map with its position alone.
layout(location = 0) in vec3 aPos;    // metres, as its model has it
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec3 aUv;     // xy its texture's, z its shape
layout(location = 3) in vec2 aFoot;   // where its card (a blade, a leaf) is rooted, x and z

layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec3 vNormal;
layout(location = 2) out vec2 vUv;
layout(location = 3) out vec4 vClip;
layout(location = 4) out vec4 vPrevClip;
layout(location = 5) flat out vec3 vColour;
layout(location = 6) flat out uint vShape;
layout(location = 7) out float vAbove;  // metres over its root
layout(location = 8) out vec3 vLocal;   // metres from its root: small numbers, for its relief's frame (sfe_relief.glsl)
layout(location = 9) flat out vec4 vZone; // rgb its zone's colour, w 1 when shown

layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};
layout(SFE_SET(0, 29), std430) readonly buffer ScatterPoses {
    SfeScatterPose poses[];
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

SFE_SCATTER_DRAW

#include "sfe_user_scatter_vertex.glsl"

void main() {
    SfeScatterPose pose = poses[SFE_INSTANCE_ID];
    uint shape = uint(aUv.z + 0.5);
    bool solid = shapes[shape].shape.z > 0.5;
    vec3 root = pose.rootScale.xyz;
    float c = pose.turn.x;
    float s = pose.turn.y;
    // One of a layer that tiles the ground (Scatter::Layer::tiles) is scaled in height alone, its spread its cell's, and
    // its height goes by the point of its cell (sfeUserScatterTileShare, the application's), so that its edge, where the
    // application has it end, runs as the place does rather than round its squares. Put shorter at a point it is drawn
    // shorter there, its blades leaning flatter, down to Scatter/tileFlattest of its height (draw.params.w), and shorter
    // than that it is drawn that tall and sinks into the ground by the rest: squashed to nothing its blades would lie on
    // the ground at their whole length, a mat of slivers seen wherever the ground drawn dips under the scatter's own;
    // sunk from any height, short grass would be the tips of tall grass. It sinks as a whole, its root with it, after the
    // application's hook and the wind have bent it about its root as it stands.
    vec3 local = aPos * pose.rootScale.w;
    vec2 foot = aFoot * pose.rootScale.w;
    if (shapes[shape].tint.w > 0.5) {
        float tall = max(pose.rootScale.w * sfeUserScatterTileShare(pose, vec2(aPos.x * c - aPos.z * s, aPos.x * s + aPos.z * c)), 0.0);
        float drawn = max(tall, draw.params.w);
        local = vec3(aPos.x, aPos.y * drawn, aPos.z);
        foot = aFoot;
        root.y -= (drawn - tall) * shapes[shape].shape.x;
    }
    local = vec3(local.x * c - local.z * s, local.y, local.x * s + local.z * c);
    foot = vec2(foot.x * c - foot.y * s, foot.x * s + foot.y * c);
    vec3 normal = vec3(aNormal.x * c - aNormal.z * s, aNormal.y, aNormal.x * s + aNormal.z * c);
    vec2 away = vec2(0.0);
    vec3 colour = pose.look.rgb;
    sfeUserScatterVertex(pose, solid, foot, local, normal, away, colour);
    // The wind's lean, the higher up the further over, by the height squared (the pose's lean is the kind's sway's).
    float height = max(local.y, 0.0);
    float swaying = height * height;
    vec2 push = pose.lean.xy * swaying + away;
    vec2 pushBefore = pose.lean.zw * swaying + away;
    vec3 moved = local + vec3(push.x, 0.0, push.y);
    vec3 world = root + moved;

    vWorld = world;
    vLocal = moved;
    vUv = aUv.xy;
    vShape = shape;
    vAbove = local.y;
    vColour = colour;
    vNormal = normal;
    float zone = pose.look.w;
    const vec3 kZoneColours[7] = vec3[7](vec3(0.0), vec3(0.1, 0.25, 1.0), vec3(0.0, 0.9, 0.9), vec3(1.0, 0.9, 0.0),
        vec3(1.0, 0.45, 0.0), vec3(1.0, 0.0, 0.0), vec3(1.0, 0.0, 1.0));
    vZone = vec4(kZoneColours[int(clamp(zone, 0.0, 6.0))], zone > 0.5 ? 1.0 : 0.0);
    if (draw.params.x > 0.5) {
        vClip = vec4(0.0);
        vPrevClip = vec4(0.0);
        gl_Position = draw.viewProj * vec4(world, 1.0);
        gl_Position.z = max(gl_Position.z, -gl_Position.w); // pancaked; see cascadeShadowMap_csm.vs
        return;
    }
    vec3 worldBefore = root + local + vec3(pushBefore.x, 0.0, pushBefore.y);
    vClip = matrices.PVNoJitter * vec4(world, 1.0);
    vPrevClip = matrices.prevPVNoJitter * vec4(worldBefore, 1.0);
    gl_Position = matrices.PV * vec4(world, 1.0);
    SFE_SCENE_CLIP(gl_Position);
}
