#version 450 core
#ifdef SFE_IMPOSTOR_POINT
#extension GL_ARB_shader_viewport_layer_array : require
#endif
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#include "sfe_wind.glsl"
#include "sfe_impostor.glsl"
#define SFE_TREE_SET 1
#define SFE_TREE_OUT readonly
#include "sfe_scene_tree.glsl"
// The scene's copies drawn as their shapes' impostors (SceneImpostors): a copy of the view's list (scene_copies.cs) a draw
// of 6 vertices, no vertex buffer -- a card facing the eye, in front of the copy's box and cut to it as the eye sees it,
// through which impostor.fs looks into the three frames the way to the eye falls between. Drawn into the G-buffer as it
// is, into a shadow cascade (and the sky's cover, which is one) as SFE_IMPOSTOR_CASCADE, into a point light's cube face
// as SFE_IMPOSTOR_POINT.
//
// A card sways with the wind as the material its record names does (sfeWindSway at each corner, the top of a tree more
// than its foot), the picture with it: impostor.fs looks into it from where the card stood still. Not in a point light's
// map, where no caster sways (pointLightMap.vs).

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};
#if !defined(SFE_IMPOSTOR_POINT)
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
#endif

#if defined(SFE_IMPOSTOR_CASCADE)
layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[6];
};
#include "sfe_cascade_push.glsl"
#elif defined(SFE_IMPOSTOR_POINT)
layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[72];
};
SFE_PUSH_BLOCK Push {
    int face;
} pc;
#else
layout(SFE_SET(0, 8), std430) readonly buffer prevModelMatrices {
    mat4 prevModel[];
};
#endif

layout(location = 0) out vec3 vCard;          // the card's point in the shape's own space, standing still
layout(location = 1) flat out vec4 vEye;      // the eye in the same (w 1), or the way the view looks there (w 0, flat views)
layout(location = 2) flat out uvec4 vIds;     // the copy's object, its shape, 1 to draw it in a flat colour
layout(location = 3) flat out uvec4 vFrames;  // the three frames the way to the eye falls between
layout(location = 4) flat out vec4 vWeights;  // and how much of each
layout(location = 5) flat out mat4 vToWorld;  // the copy's transform
layout(location = 9) flat out mat4 vToClip;   // the shape's space to the view's clip space
layout(location = 13) out vec4 vSwayClip;     // what the wind moved the card's point by, in clip space (w 0)
#if defined(SFE_IMPOSTOR_CASCADE)
layout(location = 14) flat out vec3 vLightX;  // the light's ways across its map, in the world: where a leaf's holes are
layout(location = 15) flat out vec3 vLightY;
#endif
#if !defined(SFE_IMPOSTOR_CASCADE) && !defined(SFE_IMPOSTOR_POINT)
layout(location = 14) out vec4 vClip;         // the card's point now and the frame before, for the motion
layout(location = 15) out vec4 vPrevClip;
#endif

// The least weight a frame is read at (main).
const float kImpostorLeast = 1.0 / 6.0;

void main() {
    uint slot = uint(SFE_VERTEX_ID) / 6u;
    uint corner = uint(SFE_VERTEX_ID) % 6u;
    uvec2 entry = sfeTreeImpostorItems[slot];
    uint object = entry.x;
    uint shapeIndex = entry.y & ~kSfeTreeShown;
    SfeTreeImpostor impostor = sfeTreeImpostors[shapeIndex];
    mat4 m = model[object];

#if defined(SFE_IMPOSTOR_CASCADE)
    mat4 viewProj = lightSpaceMatrices[clamp(params.cascadeLayer, 0, 5)];
#elif defined(SFE_IMPOSTOR_POINT)
    mat4 viewProj = lightSpaceMatrices[pc.face];
#else
    mat4 viewProj = matrices.PV;
#endif
    vec4 eye = sfeTreeEyeIn(m, sfeViewEye(viewProj));
    vec3 centre = impostor.centre;
    // The way to the eye from the frames' centre, the frames it falls between, and the card's axes across it.
    vec3 toEye = eye.w > 0.5 ? eye.xyz - centre : -eye.xyz;
    bool hemi = (impostor.flags & kSfeImpostorHemi) != 0u;
    float u;
    float v;
    sfeImpostorEncode(toEye.x, toEye.y, toEye.z, hemi, u, v);
    uint f0;
    uint f1;
    uint f2;
    float w0;
    float w1;
    float w2;
    sfeImpostorFramesAt(u, v, f0, f1, f2, w0, w1, w2);
    // Each weight less a sixth, the rest shared out again: as smooth from one frame to the next as the frames' own, with no
    // frame read that would add less than a sixth (frames met at the hit show much the same).
    w0 = max(w0 - kImpostorLeast, 0.0);
    w1 = max(w1 - kImpostorLeast, 0.0);
    w2 = max(w2 - kImpostorLeast, 0.0);
    float weights = w0 + w1 + w2;
    w0 /= weights;
    w1 /= weights;
    w2 /= weights;
    vec3 D = normalize(toEye);
    vec3 R;
    vec3 U;
    sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);

    // The card: the plane across D through the box's corner nearest the eye, and on it the box as the eye sees it -- each
    // corner where the line from the eye to it crosses the plane (or, for a flat view, straight along D).
    vec3 lo = impostor.lo;
    vec3 hi = impostor.hi;
    float front = -1e30;
    for (uint k = 0u; k < 8u; ++k) {
        vec3 p = vec3((k & 1u) != 0u ? hi.x : lo.x, (k & 2u) != 0u ? hi.y : lo.y, (k & 4u) != 0u ? hi.z : lo.z);
        front = max(front, dot(p - centre, D));
    }
    float eyeDepth = eye.w > 0.5 ? dot(eye.xyz - centre, D) : 1e30;
    bool drawn = eyeDepth > front + 1e-3;
    vec2 least = vec2(1e30);
    vec2 most = vec2(-1e30);
    for (uint k = 0u; k < 8u; ++k) {
        vec3 p = vec3((k & 1u) != 0u ? hi.x : lo.x, (k & 2u) != 0u ? hi.y : lo.y, (k & 4u) != 0u ? hi.z : lo.z);
        vec3 q = p;
        if (eye.w > 0.5 && drawn) {
            float t = (eyeDepth - front) / max(eyeDepth - dot(p - centre, D), 1e-6);
            q = eye.xyz + (p - eye.xyz) * t;
        }
        vec2 across = vec2(dot(q - centre, R), dot(q - centre, U));
        least = min(least, across);
        most = max(most, across);
    }
    // Two triangles: its corners 0 1 2, 2 1 3, each a bit along R and along U.
    const uint kCorner[6] = uint[6](0u, 1u, 2u, 2u, 1u, 3u);
    uint c = kCorner[corner];
    vec2 at = vec2((c & 1u) != 0u ? most.x : least.x, (c & 2u) != 0u ? most.y : least.y);
    vec3 card = centre + D * front + R * at.x + U * at.y;

    vec4 world = m * vec4(card, 1.0);
    vec3 sway = vec3(0.0);
#if !defined(SFE_IMPOSTOR_POINT)
    if (impostor.sway != kSfeTreeNone) {
        sway = sfeWindSway(world.xyz, m[3].xyz, impostor.sway, matrices.wind);
    }
#endif
    gl_Position = viewProj * vec4(world.xyz + sway, 1.0);
    vSwayClip = viewProj * vec4(sway, 0.0);
#if defined(SFE_IMPOSTOR_CASCADE)
    if (params.nearOnly < 0.5) {
        gl_Position.z = max(gl_Position.z, -gl_Position.w);
    }
    vLightX = normalize(vec3(viewProj[0][0], viewProj[1][0], viewProj[2][0]));
    vLightY = normalize(vec3(viewProj[0][1], viewProj[1][1], viewProj[2][1]));
#elif defined(SFE_IMPOSTOR_POINT)
    gl_Layer = pc.face;
#else
    SFE_SCENE_CLIP(gl_Position);
    // The frame before: the copy where it was, swaying as it was.
    mat4 before = prevModel[object];
    vec4 worldBefore = before * vec4(card, 1.0);
    if (impostor.sway != kSfeTreeNone) {
        worldBefore.xyz += sfeWindSway(worldBefore.xyz, before[3].xyz, impostor.sway, matrices.windBefore);
    }
    vClip = matrices.PVNoJitter * vec4(world.xyz + sway, 1.0);
    vPrevClip = matrices.prevPVNoJitter * worldBefore;
#endif
    // Too near for a card in front of its box: every corner the same point, nothing drawn.
    if (!drawn) {
        gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
    }
    vCard = card;
    vEye = eye;
    vIds = uvec4(object, shapeIndex, (entry.y & kSfeTreeShown) != 0u ? 1u : 0u, 0u);
    vFrames = uvec4(f0, f1, f2, 0u);
    vWeights = vec4(w0, w1, w2, 0.0);
    vToWorld = m;
    vToClip = viewProj * m;
}
