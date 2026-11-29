#version 450 core
// A displaced relief's casters' patches, between cascadeShadowMap_relief.vs and .tese: cut as the surface's own are
// (g_buffer_relief.tesc), by the camera's view and not the sun's, so the shadow is cast by the very relief the eye sees:
// fine near the eye, not cut at all past the distance the displacement reaches (SfeMaterial::relief2.w).
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(vertices = 3) out;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

layout(location = 0) in vec3 vWorld[];
layout(location = 1) in vec2 TexCoords[];
layout(location = 2) in vec2 TexCoords1[];
layout(location = 3) in uint vMaterial[];
layout(location = 4) in float vPiece[];
layout(location = 6) in vec3 vNormal[];

layout(location = 0) out vec3 tcWorld[];
layout(location = 1) out vec2 tcTexCoords[];
layout(location = 2) out vec2 tcTexCoords1[];
layout(location = 3) out uint tcMaterial[];
layout(location = 4) out float tcPiece[];
layout(location = 6) out vec3 tcNormal[];

void main() {
    tcWorld[gl_InvocationID] = vWorld[gl_InvocationID];
    tcTexCoords[gl_InvocationID] = TexCoords[gl_InvocationID];
    tcTexCoords1[gl_InvocationID] = TexCoords1[gl_InvocationID];
    tcMaterial[gl_InvocationID] = vMaterial[gl_InvocationID];
    tcPiece[gl_InvocationID] = vPiece[gl_InvocationID];
    tcNormal[gl_InvocationID] = vNormal[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;

    if (gl_InvocationID == 0) {
        SfeMaterial m = sfeMaterials[vMaterial[0]];
        vec3 eye = matrices.invView[3].xyz;
        float edgePixels = m.relief2.z;
        float far = m.relief2.w;
        // Outer edge k lies opposite control point k.
        float l0 = sfeReliefEdgeLevel(vWorld[1], vWorld[2], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        float l1 = sfeReliefEdgeLevel(vWorld[2], vWorld[0], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        float l2 = sfeReliefEdgeLevel(vWorld[0], vWorld[1], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        gl_TessLevelOuter[0] = l0;
        gl_TessLevelOuter[1] = l1;
        gl_TessLevelOuter[2] = l2;
        gl_TessLevelInner[0] = max(l0, max(l1, l2));
    }
}
