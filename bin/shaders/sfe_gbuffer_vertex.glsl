// The G-buffer's vertices for the default vertex shader (g_buffer.vs) and a furred surface's shells over them
// (g_buffer_fur.vs, SFE_GBUFFER_FUR): placed, skinned and swayed alike, a shell then raised along the normal.
#include "sfe.glsl"
#include "sfe_skin.glsl"
#include "sfe_scene.glsl"
#include "sfe_material_table.glsl"
#include "sfe_lod.glsl"
#define SFE_WIND_LIMBS
#include "sfe_wind.glsl"
// Its vertex, from the streams or a visible cluster's (SFE_CLUSTERED).
#include "sfe_vertex_input.glsl"

// invariant and `precise` on the skinning chain: otherwise the OpenGL driver and the SPIR-V path may
// fuse multiply-adds differently, and the same skinned vertex lands a few ULPs apart per backend,
// which moves triangle edges by a pixel.
invariant gl_Position;
layout(location = 0) out vec3 FragPos;
layout(location = 1) out vec2 TexCoords;
layout(location = 2) out mat3 TBN;
layout(location = 5) out vec2 TexCoords1;
layout(location = 6) flat out uint vMaterial;
// Unjittered clip positions, this frame and the last: their difference is the pixel's motion.
layout(location = 7) out vec4 vClip;
layout(location = 8) out vec4 vPrevClip;
// Where on the model this is, in world metres from its origin and before the wind: what a triplanar texture is laid
// by, so it neither slides as the model moves nor swims as it sways.
layout(location = 9) out vec3 vSurface;
// When this triangle of a cut-out surface is gone as its material dissolves (sfePieceKey).
layout(location = 12) flat out float vPiece;
// Where this is on the model at rest, in its own metres: what stays put on it as it moves, such as mud thrown on it.
layout(location = 14) out vec3 vRest;
// The model's normal there at rest.
layout(location = 15) out vec3 vRestNormal;
// The entity's words (EntityUser.h, sfe_words.glsl), words 0-3 then 4-7.
layout(location = 13) flat out uvec4 vWords;
layout(location = 16) flat out uvec4 vWordsMore;

// Each entity's words by its id, two uvec4 each (EntityUser): 0s past the buffer's end.
layout(SFE_SET(0, 37), std430) readonly buffer SfeEntityWords {
    uvec4 sfeEntityWords[];
};

// The same two, as they were last frame.
layout(SFE_SET(0, 8), std430) readonly buffer prevModelMatrices {
    mat4 prevModel[];
};
layout(SFE_SET(0, 9), std430) readonly buffer prevBonesMatrices {
    mat4 prevBones[];
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

#include "sfe_ground_patch.glsl"
#include "sfe_from_eye.glsl"

#ifdef SFE_GBUFFER_FUR
// A furred surface's shell (SFE::Fur, GeometryPass): which of how many is drawn, pushed for each; the fur's length over
// the surface (the FUR map's red); and how high this one stands in the fur, 0..1 of its length, for g_buffer_fur.fs.
#include "sfe_fur_shell.glsl"
layout(SFE_SET(1, 18)) uniform sampler2D texture_fur;
SFE_PUSH_BLOCK SfeFurShellPush {
    SfeFurShell sfeFurShell;
};
layout(location = 17) flat out float vFurHeight;
#endif

void main() {
    SFE_FETCH_VERTEX();
    SfeInstance instance = sfeInstances[SFE_INSTANCE_ID];
    uint index = instance.entity;
    vMaterial = instance.material;
#ifndef SFE_CLUSTERED
    vMaterial |= instance.cluster; // the side a transparent surface is drawn by (kSfe...Side); 0 for the rest
#endif

    SfeSkin skin = sfeSkinNone();
    SfeSkin prevSkin = sfeSkinNone();
    for (int i = 0; i < kSfeBoneInfluences; ++i) {
        int boneIdx = aBoneIds[i];
        if (boneIdx < 0) {
            continue;
        }
        sfeSkinAdd(skin, bones[instance.boneOffset + uint(boneIdx)], aWeights[i]);
        sfeSkinAdd(prevSkin, prevBones[instance.boneOffset + uint(boneIdx)], aWeights[i]);
    }
    precise mat4 BoneTransform = sfeSkinMatrix(skin);
    mat4 prevBoneTransform = sfeSkinMatrix(prevSkin);

    precise mat3 normalMatrix = mat3(model[index]) * mat3(BoneTransform);
    precise vec4 newPos = BoneTransform * vec4(aPos.xyz, 1.0);
    newPos /= newPos.w;
    precise vec4 worldPos = model[index] * newPos;
    // The same from the model's own origin, for its place on the screen (sfeClipFromEye).
    precise vec3 onModel = mat3(model[index]) * newPos.xyz;
    vSurface = worldPos.xyz - model[index][3].xyz;
    vRest = aPos;
    vRestNormal = aNormal;
    bool worded = 2u * index + 1u < uint(sfeEntityWords.length());
    vWords = worded ? sfeEntityWords[2u * index] : uvec4(0u);
    vWordsMore = worded ? sfeEntityWords[2u * index + 1u] : uvec4(0u);
    vPiece = sfePieceKey(uint(SFE_MESH_VERTEX_ID), model[index][3].xyz);
    // A plant whose model names its limbs sways limb by limb in its own axes, its normal turned with it (a sprig turning
    // in the wind catches the light and loses it); anything else by its material's sway.
    bool limbed = sfeOnLimb(aLimb);
    vec3 normal = aNormal;
    vec3 swayed = newPos.xyz;
    if (limbed) {
        sfeWindLimbs(swayed, normal, aLimb, model[index], matrices.wind);
        worldPos = model[index] * vec4(swayed, 1.0);
        onModel = mat3(model[index]) * swayed;
    } else {
        vec3 sway = sfeWindSway(worldPos.xyz, model[index][3].xyz, instance.material, matrices.wind);
        worldPos.xyz += sway;
        onModel += sway;
    }
    vec3 under = sfeUnderPatch(worldPos.xyz, instance.entity);
    onModel += under - worldPos.xyz;
    worldPos.xyz = under;

    FragPos = worldPos.xyz;
    TexCoords = aTexCoords;
    TexCoords1 = aTexCoords1;

    vec3 N = normalize(normalMatrix * normal);
    vec3 T = normalMatrix * aTangents;
    vec3 Bsrc = normalMatrix * aBiTangents;
    T = T - N * dot(N, T);
    if (dot(T, T) > 1e-8) {
        T = normalize(T);
        vec3 B = cross(N, T);
        if (dot(Bsrc, B) < 0.0) {
            B = -B;
        }
        TBN[0] = T;
        TBN[1] = B;
    } else {
        TBN[0] = vec3(0.0);
        TBN[1] = vec3(0.0);
    }
    TBN[2] = N;

#ifdef SFE_GBUFFER_FUR
    // Raised along the normal to its height in the fur, its length there, and hanging down with its weight as the square
    // of it (SFE::Fur::droop: towards the ground, but never into the surface). Fewer shells further off, spread over the
    // whole length, none past `far` (SfeMaterial::fur2.z): a shell not drawn here goes out of the view. How far off by
    // the model's origin, the same for all its vertices: by each vertex's own, a triangle across the line where a shell
    // stops being drawn had a corner out of the view and stretched across the screen.
    vec3 furOffset = vec3(0.0);
    {
        SfeMaterial furM = sfeMaterials[instance.material];
        float toEye = length(model[index][3].xyz - matrices.invView[3].xyz);
        float shown = ceil(float(sfeFurShell.shells) * (1.0 - smoothstep(0.5 * furM.fur2.z, furM.fur2.z, toEye)));
        if (furM.fur.x <= 0.0 || float(sfeFurShell.shell) > shown) {
            vFurHeight = 0.0;
            gl_Position = vec4(2.0, 2.0, 0.0, 1.0);
            return;
        }
        vFurHeight = float(sfeFurShell.shell) / shown;
        float furLength = furM.fur.x * sfeChannel(furM.channels, textureLod(texture_fur, aTexCoords * furM.uvScale, 0.0), kSfeFurChannel);
        vec3 down = vec3(0.0, -1.0, 0.0);
        vec3 hang = down - N * min(dot(down, N), 0.0);
        furOffset = furLength * (N * vFurHeight + hang * (furM.fur2.x * vFurHeight * vFurHeight));
        worldPos.xyz += furOffset;
        onModel += furOffset;
        FragPos = worldPos.xyz;
    }
#endif

    // Where this vertex was last frame, through last frame's pose and transform.
    vec4 prevPos = prevBoneTransform * vec4(aPos.xyz, 1.0);
    prevPos /= prevPos.w;
    precise vec3 fromEye = (model[index][3].xyz - matrices.eye.xyz) + onModel;
    vClip = sfeClipFromEye(matrices.PVNoJitter, fromEye);
    vec4 prevWorld = prevModel[index] * prevPos;
    precise vec3 onModelBefore = mat3(prevModel[index]) * prevPos.xyz;
    if (limbed) {
        // Its limbs walked again as they were last frame only where the wind can have moved it since by pixels enough
        // to be seen (sfeWindLimbsSpeed; on a screen 1080 lines high, sfeLodPixelsPerUnit); elsewhere where it was
        // last frame swayed as now, its motion its pose's, its model's and the camera's alone.
        vec3 was = prevPos.xyz + (swayed - newPos.xyz);
        float since = abs(matrices.wind.w - matrices.windBefore.w);
        float perMetre = sfeLodPixelsPerUnit(abs(matrices.projection[1][1])) / max(distance(FragPos, matrices.invView[3].xyz), 1e-3);
        if (sfeWindLimbsSpeed(newPos.xyz, aLimb, model[index], matrices.wind) * since * perMetre >= sfeLimbs[0].axis.y) {
            was = prevPos.xyz;
            vec3 wasNormal = aNormal;
            sfeWindLimbs(was, wasNormal, aLimb, prevModel[index], matrices.windBefore);
        }
        prevWorld = prevModel[index] * vec4(was, 1.0);
        onModelBefore = mat3(prevModel[index]) * was;
    } else {
        vec3 swayBefore = sfeWindSway(prevWorld.xyz, prevModel[index][3].xyz, instance.material, matrices.windBefore);
        prevWorld.xyz += swayBefore;
        onModelBefore += swayBefore;
    }
    onModelBefore += sfeUnderPatch(prevWorld.xyz, instance.entity) - prevWorld.xyz;
#ifdef SFE_GBUFFER_FUR
    onModelBefore += furOffset;
#endif
    vPrevClip = sfeClipFromEye(matrices.prevPVNoJitter, (prevModel[index][3].xyz - matrices.eyeBefore.xyz) + onModelBefore);

    precise vec4 clipPos = sfeClipFromEye(matrices.PV, fromEye);
    gl_Position = clipPos;
    SFE_SCENE_CLIP(gl_Position);
}
