#version 450 core
// A displaced relief's patches (SFE::Relief::displace), between g_buffer.vs and g_buffer_relief.tese: each triangle cut
// so its edges come out about the material's edge pixels on screen (SfeMaterial::relief2.z), up to 64 a side, and not
// at all past the distance its displacement reaches (relief2.w), where the parallax carries the relief. An edge's
// level is worked out from its own two ends alone, so the two triangles either side of it cut it alike and no crack opens.
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(vertices = 3) out;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

// g_buffer.vs's outputs, each control point's passed on as it is.
layout(location = 0) in vec3 FragPos[];
layout(location = 1) in vec2 TexCoords[];
layout(location = 2) in mat3 TBN[];
layout(location = 5) in vec2 TexCoords1[];
layout(location = 6) in uint vMaterial[];
layout(location = 7) in vec4 vClip[];
layout(location = 8) in vec4 vPrevClip[];
layout(location = 9) in vec3 vSurface[];
layout(location = 12) in float vPiece[];
layout(location = 13) in uvec4 vWords[];
layout(location = 14) in vec3 vRest[];
layout(location = 15) in vec3 vRestNormal[];
layout(location = 16) in uvec4 vWordsMore[];

layout(location = 0) out vec3 tcFragPos[];
layout(location = 1) out vec2 tcTexCoords[];
layout(location = 2) out mat3 tcTBN[];
layout(location = 5) out vec2 tcTexCoords1[];
layout(location = 6) out uint tcMaterial[];
layout(location = 7) out vec4 tcClip[];
layout(location = 8) out vec4 tcPrevClip[];
layout(location = 9) out vec3 tcSurface[];
layout(location = 12) out float tcPiece[];
layout(location = 13) out uvec4 tcWords[];
layout(location = 14) out vec3 tcRest[];
layout(location = 15) out vec3 tcRestNormal[];
layout(location = 16) out uvec4 tcWordsMore[];

void main() {
    tcFragPos[gl_InvocationID] = FragPos[gl_InvocationID];
    tcTexCoords[gl_InvocationID] = TexCoords[gl_InvocationID];
    tcTBN[gl_InvocationID] = TBN[gl_InvocationID];
    tcTexCoords1[gl_InvocationID] = TexCoords1[gl_InvocationID];
    tcMaterial[gl_InvocationID] = vMaterial[gl_InvocationID];
    tcClip[gl_InvocationID] = vClip[gl_InvocationID];
    tcPrevClip[gl_InvocationID] = vPrevClip[gl_InvocationID];
    tcSurface[gl_InvocationID] = vSurface[gl_InvocationID];
    tcPiece[gl_InvocationID] = vPiece[gl_InvocationID];
    tcWords[gl_InvocationID] = vWords[gl_InvocationID];
    tcRest[gl_InvocationID] = vRest[gl_InvocationID];
    tcRestNormal[gl_InvocationID] = vRestNormal[gl_InvocationID];
    tcWordsMore[gl_InvocationID] = vWordsMore[gl_InvocationID];
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;

    if (gl_InvocationID == 0) {
        SfeMaterial m = sfeMaterials[vMaterial[0]];
        vec3 eye = matrices.invView[3].xyz;
        float edgePixels = m.relief2.z;
        float far = m.relief2.w;
        // Outer edge k lies opposite control point k.
        float l0 = sfeReliefEdgeLevel(FragPos[1], FragPos[2], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        float l1 = sfeReliefEdgeLevel(FragPos[2], FragPos[0], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        float l2 = sfeReliefEdgeLevel(FragPos[0], FragPos[1], eye, edgePixels, far, matrices.projection[1][1], matrices.screen.y);
        gl_TessLevelOuter[0] = l0;
        gl_TessLevelOuter[1] = l1;
        gl_TessLevelOuter[2] = l2;
        gl_TessLevelInner[0] = max(l0, max(l1, l2));
    }
}
