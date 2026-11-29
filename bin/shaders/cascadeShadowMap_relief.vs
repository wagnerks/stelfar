#version 450 core
#include "sfe.glsl"
#include "sfe_skin.glsl"
#include "sfe_scene.glsl"
#include "sfe_material_table.glsl"
#define SFE_WIND_LIMBS
#include "sfe_wind.glsl"
// A displaced relief's casters (SFE::Relief::displace), before cascadeShadowMap_relief.tesc and .tese: each vertex
// placed as cascadeShadowMap_csm.vs places it, skinned and swayed, and left in the world with its normal, for the
// tessellation to cut and move by the heights as the surface's own is (g_buffer_relief.tese), the cascade's matrix
// applied after that.
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoords;
layout(location = 5) in ivec4 aBoneIds;
layout(location = 6) in vec4 aWeights;
layout(location = 7) in vec2 aTexCoords1;
layout(location = 8) in vec4 aColor; // a plant's vertex's limb, see g_buffer.vs

layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out vec2 TexCoords1;
layout(location = 3) flat out uint vMaterial;
layout(location = 4) flat out float vPiece; // see g_buffer.vs
layout(location = 6) out vec3 vNormal;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

const int MAX_BONE_INFLUENCE = 4;

layout(SFE_SET(0, 2), std430) readonly buffer bonesMatrices {
    mat4 bones[];
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

void main() {
    SfeInstance instance = sfeInstances[SFE_INSTANCE_ID];
    uint index = instance.entity;
    vMaterial = instance.material;

    SfeSkin skin = sfeSkinNone();
    for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
        int boneIdx = aBoneIds[i];
        if (boneIdx < 0) {
            continue;
        }
        sfeSkinAdd(skin, bones[instance.boneOffset + uint(boneIdx)], aWeights[i]);
    }
    mat4 BoneTransform = sfeSkinMatrix(skin);
    mat3 normalMatrix = mat3(model[index]) * mat3(BoneTransform);

    vec4 newPos = BoneTransform * vec4(aPos, 1.0);
    newPos /= newPos.w;

    vec4 worldPos = model[index] * newPos;
    vec3 normal = aNormal;
    if (sfeOnLimb(aColor)) {
        vec3 swayed = newPos.xyz;
        sfeWindLimbs(swayed, normal, aColor, model[index], matrices.wind);
        worldPos = model[index] * vec4(swayed, 1.0);
    } else {
        worldPos.xyz += sfeWindSway(worldPos.xyz, model[index][3].xyz, instance.material, matrices.wind);
    }
    vWorld = worldPos.xyz;
    vNormal = normalMatrix * normal;
    TexCoords = aTexCoords;
    TexCoords1 = aTexCoords1;
    vPiece = sfePieceKey(uint(SFE_MESH_VERTEX_ID), model[index][3].xyz);
    gl_Position = worldPos;
}
