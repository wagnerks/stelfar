#version 450 core
#include "sfe.glsl"
#include "sfe_skin.glsl"
#include "sfe_vertex_skin.glsl"
layout(location = 0) in vec3 aPos;
layout(location = 8) in uint aHangs; // VertexStreams::Place::hangs

#include "sfe_scene.glsl"

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
#include "sfe_from_eye.glsl"

void main() {
    SfeInstance instance = sfeInstances[SFE_INSTANCE_ID];
    uint index = instance.entity;

    sfeVertexHangs(aHangs);
    SfeSkin skin = sfeSkinNone();
    for (int i = 0; i < kSfeBoneInfluences; ++i) {
        int boneIdx = aBoneIds[i];
        if (boneIdx < 0) {
            continue;
        }
        sfeSkinAdd(skin, bones[instance.boneOffset + uint(boneIdx)], aWeights[i]);
    }
    mat4 BoneTransform = sfeSkinMatrix(skin);

    vec4 totalPosition = BoneTransform * vec4(aPos.xyz, 1.0);
    totalPosition /= totalPosition.w;
    gl_Position = sfeClipFromEye(matrices.PV, (model[index][3].xyz - matrices.eye.xyz) + mat3(model[index]) * totalPosition.xyz);
}
