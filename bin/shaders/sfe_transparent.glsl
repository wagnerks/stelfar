#ifndef SFE_TRANSPARENT_GLSL
#define SFE_TRANSPARENT_GLSL
#include "sfe_shared.glsl"
// What TransparentPass gives the fragment shader of a transparent surface -- glass.fs, or a material's own: what g_buffer.vs
// hands on, the lit scene behind (sceneCopy), the sky's reflections, the sun (params) and the material table. The
// colour is blended over what is behind premultiplied: its alpha already multiplied in. Include after sfe.glsl and
// sfe_material.glsl.
// Shared with C++: renderModule/renderPasses/TransparentPass.h is its home (renderModule/GpuShared.h).

// The eye, the picture's size, the glass's roughness and the sun (its PushConstants block).
struct SfeTransparentBlock {
    vec3 viewPos;
    float pad2;
    vec2 resolution SFE_INIT(vec2(1.f));
    float pad3;
    float roughness SFE_INIT(0.05f);
    vec3 lightDir SFE_INIT(vec3(0.f, -1.f, 0.f));
    float pad0;
    vec3 lightColor SFE_INIT(vec3(1.f));
    float pad1;
};

#ifndef SFE_SHARED_TYPES
layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in mat3 TBN;
layout(location = 5) in vec2 TexCoords1;
layout(location = 6) flat in uint sfeSidedMaterial;
// The material's index in the table, the side it is drawn by taken off (sfe_scene.glsl's kSfe...Side).
#define vMaterial (sfeSidedMaterial & 0x3FFFFFFFu)

layout(location = 0) out vec4 FragColor;

#include "sfe_transmission.glsl"
layout(SFE_SET(0, 13)) uniform samplerCube prefilterMap;
// The maps of every transparent material in one array (GpuMaterialTable::kTransparentTextureSlots); each draw holds one
// instance, so an index of its material's (albedoSlot, SfeMaterial::transparent) is constant per draw.
layout(SFE_SET(0, 16)) uniform sampler2D albedoMaps[8];

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

layout(SFE_SET(0, 15), std140) uniform PushConstants {
    SfeTransparentBlock params;
};

// Whether this is not the side the surface is being drawn by: a surface is drawn twice, its inner side and then its outer
// one over it (a closed one by the outer alone), and every transparent shader discards the other's first of all.
bool sfeOtherSide() {
    return (sfeSidedMaterial & (gl_FrontFacing ? 0x40000000u : 0x80000000u)) != 0u;
}

// A map of the material's, its slot in the array, on the set of texture coordinates its bit of uvSel says
// (MaterialRules::gBufferUvSel); slot 0, no such map, is white.
vec4 sfeTransparentTexel(float slot, uint uvBit) {
    SfeMaterial m = sfeMaterials[vMaterial];
    vec2 uv = (uint(m.uvSel + 0.5) & uvBit) != 0u ? TexCoords1 : TexCoords * m.uvScale;
    return texture(albedoMaps[uint(slot + 0.5)], uv);
}

// A normal the eye cannot see (a silhouette's, a bump's) turned as far as it can.
vec3 sfeSeenNormal(vec3 N, vec3 V) {
    float away = dot(N, V);
    return away < 0.02 ? normalize(N + V * (0.02 - away)) : N;
}

// The surface's normal turned to the eye, its normal map in it. Which side is seen is the face's to say, not the
// normal's: at a silhouette a smooth normal looks away from an eye that still sees the face. `shortened` is how much
// the map's texels under the pixel agree (sfeFilteredRoughness), 1 with no map; `unbumped` the normal with no map in it,
// a coat's over the bumps.
vec3 sfeTransparentNormal(vec3 V, out float shortened, out vec3 unbumped) {
    SfeMaterial m = sfeMaterials[vMaterial];
    // A face is told from none by how much of its sides' lengths the cross keeps, not by its own size: half a metre
    // from the eye (a windscreen from the seat) a pixel's sides are a third of a millimetre, their cross far under
    // any fixed bound.
    vec3 sideX = dFdx(FragPos);
    vec3 sideY = dFdy(FragPos);
    vec3 face = cross(sideX, sideY);
    bool faced = dot(face, face) > 1e-6 * dot(sideX, sideX) * dot(sideY, sideY);
    face = faced ? normalize(face) : V;
    face = dot(face, V) < 0.0 ? -face : face;
    bool smoothed = dot(TBN[2], TBN[2]) > 1e-4;
    vec3 N = smoothed ? normalize(TBN[2]) : face;
    float side = dot(N, face) < 0.0 ? -1.0 : 1.0;
    shortened = 1.0;
    unbumped = sfeSeenNormal(N * side, V);
    vec4 texel = sfeTransparentTexel(m.transparent.y, 2u);
    if (m.transparent.y > 0.5 && smoothed && dot(TBN[0], TBN[0]) > 1e-4) {
        vec3 map = sfeNormalTexel(m.channels, texel) * 2.0 - 1.0;
        map.y = -map.y; // OpenGL's green, up the picture, as the G-buffer's surfaces read it
        shortened = min(1.0, length(map));
        N = normalize(TBN * map);
    }
    return sfeSeenNormal(N * side, V);
}

// Where in the picture behind (sceneCopy) the eye's ray from this surface ends, bent to `ray`: followed to the opaque
// thing behind, `reach` metres at most (0: to that thing however far, and unbent where there is none). `path` is how far
// behind the surface that thing is, 0 for none.
vec2 sfeSeenThrough(vec3 ray, float reach, out float path) {
    vec2 uv = gl_FragCoord.xy / params.resolution;
    float z = textureLod(sceneDepth, uv, 0.0).r;
    path = z < 1.0 ? length(sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView) - FragPos) : 0.0;
    float along = reach <= 0.0 ? path : path > 0.0 ? min(path, reach) : reach;
    vec4 projected = matrices.PV * vec4(FragPos + ray * along, 1.0);
    if (projected.w > 0.0 && along > 0.0) {
        vec2 bent = projected.xy / projected.w * 0.5 + 0.5;
        // A bend onto the foreground would drag its silhouette across the surface.
        if (all(greaterThanEqual(bent, vec2(0.0))) && all(lessThanEqual(bent, vec2(1.0)))) {
            float behind = textureLod(sceneDepth, bent, 0.0).r;
            if (behind > 1.0 - gl_FragCoord.z && (behind < 1.0 || reach > 0.0)) {
                uv = bent;
                path = behind < 1.0 ? length(sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView) - FragPos) : 0.0;
            }
        }
    }
    return uv;
}

#endif
#endif
