#version 450 core
// A displaced relief's casters' vertices, made by the tessellation after cascadeShadowMap_relief.tesc: each moved along
// its normal by the heights as the surface's own are (g_buffer_relief.tese) -- the same share of the relief by the
// distance from the eye, the same level of the map -- then put into the cascade as cascadeShadowMap_csm.vs puts any
// caster: its matrix, pressed onto its near plane, and where it stands across the light. The heights are the one map
// the caster's group binds at 6 (GpuScene's reliefTexture: the height map, or the colour's or the normal map's alpha).
#include "sfe.glsl"
#include "sfe_material_table.glsl"
#define SFE_RELIEF_NO_DERIVATIVES
#include "sfe_relief.glsl"

layout(triangles, fractional_odd_spacing, ccw) in;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

layout(SFE_SET(0, 11), std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[6];
};

layout(SFE_SET(1, 6)) uniform sampler2D reliefHeights;

SFE_PUSH_BLOCK PushConstants {
    int cascadeLayer;
    float leafLight; // cascadeShadowMap.fs
    float nearOnly;  // cascadeShadowMap_csm.vs
} params;

layout(location = 0) in vec3 tcWorld[];
layout(location = 1) in vec2 tcTexCoords[];
layout(location = 2) in vec2 tcTexCoords1[];
layout(location = 3) in uint tcMaterial[];
layout(location = 4) in float tcPiece[];
layout(location = 6) in vec3 tcNormal[];

// As cascadeShadowMap_csm.vs hands them to the casters' fragment shaders.
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out vec2 TexCoords1;
layout(location = 3) flat out uint vMaterial;
layout(location = 4) flat out float vPiece;
layout(location = 5) out vec2 vAcross;

void main() {
    vec3 b = gl_TessCoord;
    vec3 place = tcWorld[0] * b.x + tcWorld[1] * b.y + tcWorld[2] * b.z;
    vec3 normal = tcNormal[0] * b.x + tcNormal[1] * b.y + tcNormal[2] * b.z;
    TexCoords = tcTexCoords[0] * b.x + tcTexCoords[1] * b.y + tcTexCoords[2] * b.z;
    TexCoords1 = tcTexCoords1[0] * b.x + tcTexCoords1[1] * b.y + tcTexCoords1[2] * b.z;
    vMaterial = tcMaterial[0];
    vPiece = tcPiece[0];

    SfeMaterial m = sfeMaterials[tcMaterial[0]];
    float distance = length(place - matrices.invView[3].xyz);
    float carried = sfeReliefDisplaced(distance, m.relief2.w);
    float normalLength = length(normal);
    if (m.relief.x > 0.0 && carried > 0.0 && normalLength > 1e-6) {
        float piece = sfeReliefPieceMetres(m.relief2.z, distance, matrices.projection[1][1]);
        float lod = sfeReliefMeshLod(tcWorld[0], tcWorld[1], tcWorld[2], tcTexCoords[0], tcTexCoords[1], tcTexCoords[2], b,
            vec2(textureSize(reliefHeights, 0)) * m.uvScale, piece);
        int component = sfeChannelIndex(m.channels, kSfeHeightChannel) | ((uint(m.relief2.y + 0.5) & 8u) != 0u ? 4 : 0);
        float height = sfeReliefValue(component, textureLod(reliefHeights, TexCoords * m.uvScale, lod));
        place += (normal / normalLength) * ((height - m.relief.y) * m.relief.x * carried);
    }

    int layer = clamp(params.cascadeLayer, 0, 5);
    mat4 light = lightSpaceMatrices[layer];
    gl_Position = light * vec4(place, 1.0);
    // Pancaked, as cascadeShadowMap_csm.vs does: a caster up-sun of the cascade's near plane pressed onto it, but in a
    // cascade that holds only what stands near it.
    if (params.nearOnly < 0.5) {
        gl_Position.z = max(gl_Position.z, -gl_Position.w);
    }
    vAcross = vec2(dot(place, normalize(vec3(light[0][0], light[1][0], light[2][0]))),
                   dot(place, normalize(vec3(light[0][1], light[1][1], light[2][1]))));
}
