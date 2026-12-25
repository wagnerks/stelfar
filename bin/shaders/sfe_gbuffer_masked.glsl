#ifndef SFE_GBUFFER_MASKED_GLSL
#define SFE_GBUFFER_MASKED_GLSL
// The G-buffer surface of a cut-out material, leaves, a fence, grass cards: g_buffer_masked.fs. With the cut-out pre-pass
// (GeometryPass, GraphicsSettings::cutoutPrepass) g_buffer_masked_depth.fs defines SFE_GBUFFER_PREPASS and keeps the
// cut alone, to lay the depth, and g_buffer_masked_early.fs shades the surface where that depth is its own. One text
// for the three, so the pre-pass cuts exactly where the surface does: anywhere else a pixel would keep a leaf's depth
// with nothing shaded at it, or lose the leaf. The application has its say over the surface as over the default one
// (sfe_user_surface.glsl), after the cut: the pre-pass never calls it.
#include "sfe.glsl"
#include "sfe_material.glsl"
// Which texels of a dissolving piece stay, and in what colour: the application's (sfe_user_dissolve.glsl). Included
// for all three, the depth pre-pass too, as it cuts the dissolving pieces as the surface does.
#include "sfe_user_dissolve.glsl"
layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in mat3 TBN;
layout(location = 5) in vec2 TexCoords1;
layout(location = 6) flat in uint vMaterial;
layout(location = 7) in vec4 vClip;
layout(location = 8) in vec4 vPrevClip;
layout(location = 9) in vec3 vSurface;
layout(location = 12) flat in float vPiece;
layout(location = 14) in vec3 vRest;

#ifndef SFE_GBUFFER_PREPASS
layout(location = 0) out vec4 gMaterial;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedoSpec;
layout(location = 3) out vec4 gVelocity;
layout(location = 4) out vec4 gEmissive;
#endif

layout(SFE_SET(1, 1)) uniform sampler2D texture_diffuse1;
layout(SFE_SET(1, 2)) uniform sampler2D normalMap;
layout(SFE_SET(1, 3)) uniform sampler2D texture_specular1;
layout(SFE_SET(1, 4)) uniform sampler2D texture_roughness;
layout(SFE_SET(1, 5)) uniform sampler2D texture_metallic;
layout(SFE_SET(1, 6)) uniform sampler2D texture_subsurface;
layout(SFE_SET(1, 11)) uniform sampler2D texture_occlusion;
layout(SFE_SET(1, 12)) uniform sampler2D texture_emissive;

// The camera, for which way a card faces it (bit 512 below).
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
#include "sfe_from_eye.glsl"
#include "sfe_surface_steps.glsl"

#define pc sfeMaterials[vMaterial]

// The first set tiled by the material's uvScale, as the surface's (sfe_gbuffer_surface.glsl); the second as it is.
vec2 uvOf(uint bit) {
    return ((uint(pc.uvSel + 0.5) & bit) != 0u) ? TexCoords1 : TexCoords * pc.uvScale;
}

#ifndef SFE_GBUFFER_PREPASS
// The application's own say over the surface (sfe_user_surface.glsl), as over the default one: included after the
// inputs, the material's textures, its entry pc and uvOf, which its body may read.
#include "sfe_user_surface.glsl"
#endif

// Crossed cards that fade turned edge-on (bit 512, MaterialComponent::edgeFade): a card is gone where it faces the eye
// less than kSfeEdgeGone (the cosine between its face and the way to the eye), whole from kSfeEdgeWhole, dithered between.
// Of three cards square to each other one always faces the eye at 0.577 or more.
const float kSfeEdgeGone = 0.12;
const float kSfeEdgeWhole = 0.4;

void main() {
    // The card's own face, before anything is discarded: derivatives are the quad's.
    sfeTakeSteps(sfeWayFromEye(dFdx(vClip)), sfeWayFromEye(dFdy(vClip)));
    const vec3 dpx = sfePlaceX;
    const vec3 dpy = sfePlaceY;
    const vec3 faceAxis = cross(dpx, dpy);
    vec2 uvNrm = uvOf(2u);
    const vec2 duvx = dFdx(uvNrm);
    const vec2 duvy = dFdy(uvNrm);
    if (sfeNearFaded(gl_FragCoord)) {
        discard;
    }
    uint maps = uint(pc.mapMask + 0.5);
    vec2 uvDiff = uvOf(1u);
    vec2 uvSpec = uvOf(4u);
    vec2 uvRough = uvOf(8u);
    vec2 uvMetal = uvOf(16u);
    vec2 uvSss = uvOf(32u);
    vec2 uvAo = uvOf(64u);

    float cutoff = pc.alphaCutoff > 0.0 ? pc.alphaCutoff : 0.4;
    // Filtered, not level 0: reading the mask at the top level made the coverage of a distant character
    // depend on which single texel the jitter happened to land on. The level is the hardware's, so the
    // anisotropic filter still applies and the two backends pick it the same way.
    float diffLod = textureQueryLod(texture_diffuse1, uvDiff).y;
    float mask = texture(texture_diffuse1, uvDiff, matrices.detail.x).a;
    if ((maps & 8u) != 0u && mask > 0.99) {
        mask = max(sfeChannel(pc.channels, texture(texture_specular1, uvSpec, matrices.detail.x), kSfeSpecularChannel),
                   sfeChannel(pc.channels, texture(texture_roughness, uvRough, matrices.detail.x), kSfeRoughnessChannel));
    }
    uint uvBits = uint(pc.uvSel + 0.5);
    if ((uvBits & 1u) == 0u && (uvBits & 6u) != 0u) {
        mask = min(mask, texture(texture_diffuse1, TexCoords1, matrices.detail.x).a);
    }
    float cutoutFade = sfeCutoutFade(texture_diffuse1, diffLod);
    if (cutoff > 1.0) {
        float cov = mix(clamp(cutoff - 1.0, 0.05, 1.0), 1.0, cutoutFade);
        mask = min(mask, cov);
        float d = sfeCutoutDither(texture_diffuse1, uvDiff, diffLod);
        if (mask < d) {
            discard;
        }
    } else if (mask < cutoff * (1.0 - cutoutFade)) {
        discard;
    }
    if ((maps & 512u) != 0u) {
        const vec3 eye = -transpose(mat3(matrices.view)) * matrices.view[3].xyz;
        const float facing = abs(dot(normalize(faceAxis), normalize(eye - FragPos)));
        const float stays = smoothstep(kSfeEdgeGone, kSfeEdgeWhole, facing);
        if (stays < 1.0 && stays <= sfeCutoutDither(texture_diffuse1, uvDiff, diffLod)) {
            discard;
        }
    }
    vec4 diff = texture(texture_diffuse1, uvDiff, matrices.detail.x);
    diff.rgb = sfeMaskedAlbedo(texture_diffuse1, uvDiff, diff);

#ifndef SFE_GBUFFER_PREPASS
    gNormal.a = (1.0 - gl_FragCoord.z) / gl_FragCoord.w;

    vec3 geomN = normalize(TBN[2]);
    // A cut-out bounding a body (bit 256, MaterialComponent::thickness) seen from behind is that body's inside: its normal
    // turned round, so a bough's underside lies in its own shade where a thin leaf's is lit as its top.
    const bool insideFace = (maps & 256u) != 0u && !gl_FrontFacing;
    if (insideFace) {
        geomN = -geomN;
    }
    // The normal map over the vertex normal, as the surface's (sfe_gbuffer_surface.glsl), the picture's u and v across
    // the card worked out from how the position and the coordinates change between pixels, not the mesh's tangents: a
    // card's normal may lie in its own plane (crossed cards lit as the body of a crown: a tuft's ball is in its map), and
    // tangents made square to that normal fold up. A map's mips take a relief smaller than a pixel down to the vertex
    // normal; how much shorter their average is says how much the normals under the pixel disagree.
    float normalLen = 1.0;
    vec3 nSample = sfeNormalTexel(pc.channels, texture(normalMap, uvNrm, matrices.detail.x));
    if (!insideFace && dot(nSample, nSample) >= 0.02) {
        vec3 nts = nSample * 2.0 - 1.0;
        nts.y = -nts.y;   // OpenGL's green, up the picture; v runs down it
        normalLen = min(1.0, length(nts));
        const vec3 acrossY = cross(dpy, faceAxis);
        const vec3 acrossX = cross(faceAxis, dpx);
        const vec3 alongU = acrossY * duvx.x + acrossX * duvy.x;
        const vec3 alongV = acrossY * duvx.y + acrossX * duvy.y;
        const float unitLen = inversesqrt(max(max(dot(alongU, alongU), dot(alongV, alongV)), 1e-30));
        const vec3 mapped = alongU * (unitLen * nts.x) + alongV * (unitLen * nts.y) + geomN * nts.z;
        if (dot(mapped, mapped) > 1e-12) {
            geomN = normalize(mapped);
        }
    }
    gNormal.xyz = geomN;
#endif

    vec3 linAlb = pow(diff.rgb, vec3(2.2)) * pc.tint;
    // A piece dissolving, as in the default surface (sfe_gbuffer_surface.glsl).
    if (vPiece < pc.dissolve) {
        if (!sfeUserDissolveKeeps(linAlb)) {
            discard;
        }
        linAlb = sfeUserDissolved(linAlb);
    }
    // The pre-pass stops at the last cut: what follows only shades the surface.
#ifndef SFE_GBUFFER_PREPASS
    float roughness = pc.matRoughness;
    if ((maps & 1u) != 0u) {
        roughness = sfeChannel(pc.channels, texture(texture_roughness, uvRough, matrices.detail.x), kSfeRoughnessChannel);
    } else if ((maps & 4u) != 0u) {
        roughness = 1.0 - sfeChannel(pc.channels, texture(texture_specular1, uvSpec, matrices.detail.x), kSfeSpecularChannel);
    }
    float metallic = pc.matMetallic;
    if ((maps & 2u) != 0u) {
        metallic = sfeChannel(pc.channels, texture(texture_metallic, uvMetal, matrices.detail.x), kSfeMetallicChannel);
    }
    // The application's look over it (sfe_user_surface.glsl), as over the default surface's cut-out: it keeps its own
    // normal.
    vec3 userN = geomN;
    sfeUserSurface(linAlb, userN, roughness, metallic);
    gAlbedoSpec.rgb = linAlb;
    metallic *= 1.0 - clamp(pc.clearcoat, 0.0, 1.0);
    if ((maps & 8u) != 0u) {
        metallic = 0.0;
    }

    float specF = pc.specFactor;
    if ((maps & 1u) != 0u && (maps & 4u) != 0u) {
        specF *= sfeChannel(pc.channels, texture(texture_specular1, uvSpec, matrices.detail.x), kSfeSpecularChannel);
    }
    float coat = pc.clearcoat;
    sfeUserSurfaceLate(roughness, metallic, specF, coat);

    gAlbedoSpec.a = clamp(sfeFilteredRoughness(geomN, roughness, normalLen), 0.04, 1.0);
    // How much light comes through it, under no coat: less where a body (bit 256) is thick. A thin sheet (bit 16) is shaded as one.
    const float through = sfeThrough(pc.relief2.x, (maps & 256u) != 0u ? texture(texture_subsurface, uvSss, matrices.detail.x).g : 0.0);
    const bool thin = pc.clearcoat < 0.01 && (maps & 16u) != 0u;
    gMaterial = sfeGBufferMaterial(metallic, specF, thin ? kSfeShadeThin : kSfeShadeLit, coat, pc.clearcoat < 0.01 ? through : clamp(pc.clearcoatRough, 0.04, 1.0));
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 1.0 - sfeChannel(pc.channels, texture(texture_occlusion, uvAo, matrices.detail.x), kSfeOcclusionChannel));
    // A body's inside (bit 256 seen from behind) lies in its own shade: none of the light its outside gives off.
    const bool inside = (maps & 256u) != 0u && !gl_FrontFacing;
    const vec3 ownLight = inside ? vec3(0.0) : vec3(pc.emissiveR, pc.emissiveG, pc.emissiveB);
    if ((maps & kSfeOwnColourFill) != 0u) {
        // A fill with no picture of its own: the shade in the colour it is drawn in here.
        gEmissive = sfeGBufferOwnFill(ownLight, linAlb);
    } else {
        gEmissive = sfeGBufferEmissive(ownLight, texture_emissive, uvOf(128u));
        // Bit 1024: that light is a fill of its shade, dimmed with the sky's (MaterialComponent::fillLight).
        gEmissive.a = (maps & 1024u) != 0u ? 1.0 : 0.0;
    }
#endif
}

#endif
