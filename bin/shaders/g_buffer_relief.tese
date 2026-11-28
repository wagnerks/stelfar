#version 450 core
// A displaced relief's vertices (SFE::Relief::displace), made by the tessellation between g_buffer.vs and the surface:
// each one put together from its patch's three as g_buffer.vs left them, then moved along its normal by the heights,
// (h - mid) * depth, all of it near the eye and none past the distance the displacement reaches (sfeReliefDisplaced),
// where the parallax takes it over. The heights are read at the map's level whose texels are about as big as the
// pieces the patch is cut into: finer would shimmer as the pieces slide over the texels. That level is worked out from
// the vertex's own edge where it lies on one, so the two patches either side of an edge move it alike.
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(triangles, fractional_odd_spacing, ccw) in;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

layout(SFE_SET(1, 1)) uniform sampler2D texture_diffuse1;
layout(SFE_SET(1, 2)) uniform sampler2D normalMap;
layout(SFE_SET(1, 17)) uniform sampler2D texture_height;

layout(location = 0) in vec3 tcFragPos[];
layout(location = 1) in vec2 tcTexCoords[];
layout(location = 2) in mat3 tcTBN[];
layout(location = 5) in vec2 tcTexCoords1[];
layout(location = 6) in uint tcMaterial[];
layout(location = 7) in vec4 tcClip[];
layout(location = 8) in vec4 tcPrevClip[];
layout(location = 9) in vec3 tcSurface[];
layout(location = 12) in float tcPiece[];
layout(location = 13) in uvec4 tcWords[];
layout(location = 14) in vec3 tcRest[];
layout(location = 15) in vec3 tcRestNormal[];
layout(location = 16) in uvec4 tcWordsMore[];

// As g_buffer.vs hands them to the surface.
layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out mat3 TBN;
layout(location = 5) out vec2 TexCoords1;
layout(location = 6) flat out uint vMaterial;
layout(location = 7) out vec4 vClip;
layout(location = 8) out vec4 vPrevClip;
layout(location = 9) out vec3 vSurface;
layout(location = 12) flat out float vPiece;
layout(location = 13) flat out uvec4 vWords;
layout(location = 14) out vec3 vRest;
layout(location = 15) out vec3 vRestNormal;
layout(location = 16) flat out uvec4 vWordsMore;

// The relief's height map as its channel says (SfeMaterial::relief2.x), the other way up where flag 8 says: at a
// level; and its size.
float sfeHeightAt(float channel, bool invert, vec2 uv, float lod) {
    int flip = invert ? 4 : 0;
    if (channel < 0.5) {
        return sfeReliefValue(0 | flip, textureLod(texture_height, uv, lod));
    }
    if (channel < 1.5) {
        return sfeReliefValue(3 | flip, textureLod(texture_diffuse1, uv, lod));
    }
    return sfeReliefValue(3 | flip, textureLod(normalMap, uv, lod));
}
vec2 sfeHeightSize(float channel) {
    return vec2(channel < 0.5 ? textureSize(texture_height, 0) : channel < 1.5 ? textureSize(texture_diffuse1, 0) : textureSize(normalMap, 0));
}

void main() {
    precise vec3 b = gl_TessCoord;
    precise vec3 place = tcFragPos[0] * b.x + tcFragPos[1] * b.y + tcFragPos[2] * b.z;
    TexCoords = tcTexCoords[0] * b.x + tcTexCoords[1] * b.y + tcTexCoords[2] * b.z;
    TexCoords1 = tcTexCoords1[0] * b.x + tcTexCoords1[1] * b.y + tcTexCoords1[2] * b.z;
    TBN[0] = tcTBN[0][0] * b.x + tcTBN[1][0] * b.y + tcTBN[2][0] * b.z;
    TBN[1] = tcTBN[0][1] * b.x + tcTBN[1][1] * b.y + tcTBN[2][1] * b.z;
    TBN[2] = tcTBN[0][2] * b.x + tcTBN[1][2] * b.y + tcTBN[2][2] * b.z;
    vec3 surface = tcSurface[0] * b.x + tcSurface[1] * b.y + tcSurface[2] * b.z;
    vec4 clip = tcClip[0] * b.x + tcClip[1] * b.y + tcClip[2] * b.z;
    vec4 prevClip = tcPrevClip[0] * b.x + tcPrevClip[1] * b.y + tcPrevClip[2] * b.z;
    vRest = tcRest[0] * b.x + tcRest[1] * b.y + tcRest[2] * b.z;
    vRestNormal = tcRestNormal[0] * b.x + tcRestNormal[1] * b.y + tcRestNormal[2] * b.z;
    vMaterial = tcMaterial[0];
    vPiece = tcPiece[0];
    vWords = tcWords[0];
    vWordsMore = tcWordsMore[0];

    SfeMaterial m = sfeMaterials[tcMaterial[0]];
    vec3 offset = vec3(0.0);
    float distance = length(place - matrices.invView[3].xyz);
    float carried = sfeReliefDisplaced(distance, m.relief2.w);
    float normalLength = length(TBN[2]);
    if (m.relief.x > 0.0 && carried > 0.0 && normalLength > 1e-6) {
        float channel = m.relief2.x;
        float piece = sfeReliefPieceMetres(m.relief2.z, distance, matrices.projection[1][1], matrices.screen.y);
        float lod = sfeReliefMeshLod(tcFragPos[0], tcFragPos[1], tcFragPos[2], tcTexCoords[0], tcTexCoords[1], tcTexCoords[2], b,
            sfeHeightSize(channel) * m.uvScale, piece);
        vec2 uv = TexCoords * m.uvScale;
        float height = sfeHeightAt(channel, (uint(m.relief2.y + 0.5) & 8u) != 0u, uv, lod);
        offset = (TBN[2] / normalLength) * ((height - m.relief.y) * m.relief.x * carried);
    }

    FragPos = place + offset;
    vSurface = surface + offset;
    vClip = clip + matrices.PVNoJitter * vec4(offset, 0.0);
    vPrevClip = prevClip + matrices.prevPVNoJitter * vec4(offset, 0.0);
    gl_Position = matrices.PV * vec4(FragPos, 1.0);
    SFE_SCENE_CLIP(gl_Position);
}
