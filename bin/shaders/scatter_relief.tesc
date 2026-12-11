#version 450 core
// A solid shape's patches with a relief (ScatterPass: a moss cushion), between scatter.vs and scatter_relief.tese: each
// triangle cut so its edges come out about its relief's edge pixels on screen, up to 64 a side, and not at all past the
// distance its relief is displaced to. By the camera in a shadow map too, so it casts the shadow of the very relief the
// eye sees, but no finer than the map's texels (draw.params.y pieces a metre at most): a finer cut leaves the map as it
// is. An edge's level from its own two ends alone (sfeReliefEdgeLevel): no crack between two.
#include "sfe.glsl"
#include "sfe_scatter.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(vertices = 3) out;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};

SFE_SCATTER_DRAW

layout(location = 0) in vec3 vWorld[];
layout(location = 1) in vec3 vNormal[];
layout(location = 2) in vec2 vUv[];
layout(location = 3) in vec4 vClip[];
layout(location = 4) in vec4 vPrevClip[];
layout(location = 5) flat in vec3 vColour[];
layout(location = 6) flat in uint vShape[];
layout(location = 7) in float vAbove[];
layout(location = 8) in vec3 vLocal[];
layout(location = 9) flat in vec4 vZone[];

layout(location = 0) out vec3 tcWorld[];
layout(location = 1) out vec3 tcNormal[];
layout(location = 2) out vec2 tcUv[];
layout(location = 3) out vec4 tcClip[];
layout(location = 4) out vec4 tcPrevClip[];
layout(location = 5) out vec3 tcColour[];
layout(location = 6) out uint tcShape[];
layout(location = 7) out float tcAbove[];
layout(location = 8) out vec3 tcLocal[];
layout(location = 9) out vec4 tcZone[];

void main() {
    tcWorld[gl_InvocationID] = vWorld[gl_InvocationID];
    tcNormal[gl_InvocationID] = vNormal[gl_InvocationID];
    tcUv[gl_InvocationID] = vUv[gl_InvocationID];
    tcClip[gl_InvocationID] = vClip[gl_InvocationID];
    tcPrevClip[gl_InvocationID] = vPrevClip[gl_InvocationID];
    tcColour[gl_InvocationID] = vColour[gl_InvocationID];
    tcShape[gl_InvocationID] = vShape[gl_InvocationID];
    tcAbove[gl_InvocationID] = vAbove[gl_InvocationID];
    tcLocal[gl_InvocationID] = vLocal[gl_InvocationID];
    tcZone[gl_InvocationID] = vZone[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;

    if (gl_InvocationID == 0) {
        float l0 = 1.0;
        float l1 = 1.0;
        float l2 = 1.0;
        SfeScatterShape shape = shapes[vShape[0]];
        if (sfeScatterRelief(shape)) {
            vec3 eye = matrices.invView[3].xyz;
            // Outer edge k lies opposite control point k.
            l0 = sfeReliefEdgeLevel(vWorld[1], vWorld[2], eye, shape.relief.z, shape.relief.w, matrices.projection[1][1]);
            l1 = sfeReliefEdgeLevel(vWorld[2], vWorld[0], eye, shape.relief.z, shape.relief.w, matrices.projection[1][1]);
            l2 = sfeReliefEdgeLevel(vWorld[0], vWorld[1], eye, shape.relief.z, shape.relief.w, matrices.projection[1][1]);
            if (draw.params.y > 0.0) {
                l0 = min(l0, max(length(vWorld[1] - vWorld[2]) * draw.params.y, 1.0));
                l1 = min(l1, max(length(vWorld[2] - vWorld[0]) * draw.params.y, 1.0));
                l2 = min(l2, max(length(vWorld[0] - vWorld[1]) * draw.params.y, 1.0));
            }
        }
        gl_TessLevelOuter[0] = l0;
        gl_TessLevelOuter[1] = l1;
        gl_TessLevelOuter[2] = l2;
        gl_TessLevelInner[0] = max(l0, max(l1, l2));
    }
}
