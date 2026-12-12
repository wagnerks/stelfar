#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_impostor.glsl"
#define SFE_TREE_SET 1
#define SFE_TREE_OUT readonly
#include "sfe_scene_tree.glsl"
// A copy drawn as its shape's impostor (impostor.vs): the eye's ray through the card's point met with the shape where
// the frame the way to the eye falls nearest says -- where the ray crosses that frame's plane through the shape's centre,
// then once more where it crosses the depth the frame holds there --, and the three frames the way falls between read
// at that point, so what each saw lands where it is, blended by their weights and by how much of each is there (the
// roughness, the metalness and the openness, of little detail, the most covering frame's alone). One frame finds the
// depth: each finding its own read each twice more, for a point the nearest already places. What is there stops the ray
// as often as it covers, by noise (as a voxel does): the light through a crown's edge is what its frames let through.
// The depth is the hit's, never nearer than the card: the depth test before the shader still holds.
//
// The frames hold what the shape's surface was at rest with nothing of the application's over it (SceneImpostors' bake);
// in the G-buffer the application has its say over it here, a surface with no maps, as over a voxel (voxel.fs).

layout(location = 0) in vec3 vCard;
layout(location = 1) flat in vec4 vEye;
layout(location = 2) flat in uvec4 vIds;
layout(location = 3) flat in uvec4 vFrames;
layout(location = 4) flat in vec4 vWeights;
layout(location = 5) flat in mat4 vToWorld;
layout(location = 9) flat in mat4 vToClip;
layout(location = 13) in vec4 vSwayClip;
#if defined(SFE_IMPOSTOR_CASCADE)
layout(location = 14) flat in vec3 vLightX;   // the light's ways across its map, in the world (impostor.vs)
layout(location = 15) flat in vec3 vLightY;
#endif

// The impostors' pictures (SceneImpostors), a layer a shape, kSfeImpostorFrames x kSfeImpostorFrames frames a layer, each
// level a frame's half: the albedo (linear, its sRGB format's) and how much of the texel is covered, every value but the
// coverage times it, so a filtered read over the shape's edge is divided back by the coverage it read; the normal in the
// shape's space and the depth towards the frame's eye (a share of the radius, -1..1), each as 0..1; the roughness, the
// metalness and the occlusion map's openness, and, as it is, the part most of the texel is (over 255).
layout(SFE_SET(1, 70)) uniform sampler2DArray sfeImpostorColour;
layout(SFE_SET(1, 71)) uniform sampler2DArray sfeImpostorShape;
layout(SFE_SET(1, 72)) uniform sampler2DArray sfeImpostorSurface;

#if defined(SFE_IMPOSTOR_CASCADE)
#include "sfe_cascade_push.glsl"
layout(depth_greater) out float gl_FragDepth;
#elif defined(SFE_IMPOSTOR_POINT)
layout(depth_greater) out float gl_FragDepth;
#else
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(location = 14) in vec4 vClip;
layout(location = 15) in vec4 vPrevClip;
// The scene's depth is reversed: a hit behind the card is nearer 0.
layout(depth_less) out float gl_FragDepth;
layout(location = 0) out vec4 gMaterial;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedoSpec;
layout(location = 3) out vec4 gVelocity;
layout(location = 4) out vec4 gEmissive;
// Each copy's words by its id (EntityUser, binding 37 of the frame's set, as sfe_gbuffer_vertex.glsl reads them): the
// copy's, set for the application's hook -- but in the variant drawn for the copies with no words of their own
// (SFE_NO_WORDS: the impostors' list's first part, sfe_scene_tree.glsl's TreeImpostorItems), where they are 0s and the
// hook's code for the kinds that write them is left out.
#if !defined(SFE_NO_WORDS)
layout(SFE_SET(0, 37), std430) readonly buffer SfeEntityWords {
    uvec4 sfeEntityWords[];
};
#define SFE_WORDS_SET
#endif
#include "sfe_words.glsl"
// The application's say over the surface (sfe_user_surface.glsl, which says what each of these is for a surface with no
// maps), its inputs set at the hit before the calls.
#define SFE_SURFACE_UNMAPPED
vec3 FragPos;
mat3 TBN;
vec3 vSurface;
vec3 vRest;
vec3 vRestNormal;
float vPiece;
float sfeSurfaceOcclusion;
uint sfeSurfaceMaterial;
#define pc sfeMaterials[sfeSurfaceMaterial]
#include "sfe_user_surface.glsl"
#endif

// Where a frame's point (0..1 across it each way) lies in the atlas, of a shape's place (sfeImpostorPlace) in `layer` whose
// frames are `texels` along a side at their finest, read at `lod`: kept half a texel of that level inside the frame, so the
// filter reads nothing of the frame beside it.
vec3 sfeImpostorAt(uint layer, uint place, float texels, uint frame, vec2 uv, float lod) {
    float inside = 0.5 * exp2(lod) / texels;
    uv = clamp(uv, vec2(inside), vec2(1.0 - inside));
    vec2 cell = vec2(float(frame % kSfeImpostorFrames), float(frame / kSfeImpostorFrames));
    vec2 first = vec2(float(sfeImpostorPlaceX(place)), float(sfeImpostorPlaceY(place))) / float(kSfeImpostorCells);
    float share = 1.0 / float(1u << sfeImpostorPlaceSize(place));
    return vec3(first + (cell + uv) / float(kSfeImpostorFrames) * share, float(layer));
}

void main() {
    SfeTreeImpostor impostor = sfeTreeImpostors[vIds.y];
    bool hemi = (impostor.flags & kSfeImpostorHemi) != 0u;
    float span = 2.0 * impostor.radius;
    // The level a texel of which a pixel covers, by the card's own (a little finer than the surface behind it), the nearest
    // whole one (each read of one level alone): first, before anything differs from one pixel to the next.
    float footprint = max(length(dFdx(vCard)), length(dFdy(vCard)));
    uint size = sfeImpostorPlaceSize(impostor.place);
    float texels = float(kSfeImpostorTexels >> size);
#if defined(SFE_IMPOSTOR_CASCADE) || defined(SFE_IMPOSTOR_POINT)
    const float finer = 0.0;
#else
    // By the picture's pixels, where the resolve draws the render up: as the surfaces' textures are read (patchDeepest.w).
    float finer = matrices.patchDeepest.w;
#endif
    float lod = floor(clamp(log2(max(footprint * texels / span, 1e-6)) + finer, 0.0, float(kSfeImpostorLevels - 1u - size)) + 0.5);
    // The ray through the card's point, in the shape's space, from the centre.
    vec3 d = vEye.w > 0.5 ? vCard - vEye.xyz : vEye.xyz;
    if (dot(d, d) < 1e-20) {
        discard;
    }
    d = normalize(d);
    vec3 from = vCard - impostor.centre;

    // Where the ray meets the shape, by the frame the way to the eye falls nearest: where it crosses that frame's plane
    // through the centre, then the depth the frame holds there (none there: that plane).
    uint near = vWeights.y > vWeights.x ? (vWeights.z > vWeights.y ? 2u : 1u) : (vWeights.z > vWeights.x ? 2u : 0u);
    vec3 p = from - d * dot(from, d);
    {
        uint frame = vFrames[near];
        vec3 D;
        sfeImpostorDecode(sfeImpostorFramePlace(frame % kSfeImpostorFrames), sfeImpostorFramePlace(frame / kSfeImpostorFrames), hemi, D.x, D.y, D.z);
        vec3 R;
        vec3 U;
        sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
        float facing = dot(d, D);
        if (facing < -0.05) {
            p = from - d * (dot(from, D) / facing);
            vec2 uv = vec2(dot(p, R), dot(p, U)) / span + 0.5;
            if (all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
                vec3 at = sfeImpostorAt(impostor.layer, impostor.place, texels, frame, uv, lod);
                float here = textureLod(sfeImpostorColour, at, lod).a;
                // All a frame holds is times its coverage.
                if (here > 1.0 / 255.0) {
                    float depth = (textureLod(sfeImpostorShape, at, lod).a / here * 2.0 - 1.0) * impostor.radius;
                    p = from + d * ((depth - dot(from, D)) / facing);
                }
            }
        }
    }
    // The three frames read at that one point, blended by their weights and by how much of each is there (the
    // roughness, the metalness and the openness, of little detail, the most covering frame's alone).
    float covered = 0.0;
    vec3 albedo = vec3(0.0);
    vec4 shape = vec4(0.0);
    float most = 0.0;
    float mostCover = 1.0;
    vec3 mostAt = vec3(0.0);
    for (uint k = 0u; k < 3u; ++k) {
        uint frame = vFrames[k];
        float weight = vWeights[k];
        if (weight <= 0.0) {
            continue;
        }
        vec3 D;
        sfeImpostorDecode(sfeImpostorFramePlace(frame % kSfeImpostorFrames), sfeImpostorFramePlace(frame / kSfeImpostorFrames), hemi, D.x, D.y, D.z);
        vec3 R;
        vec3 U;
        sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
        // A ray along the frame's plane sees nothing of it.
        if (dot(d, D) > -0.05) {
            continue;
        }
        vec2 uv = vec2(dot(p, R), dot(p, U)) / span + 0.5;
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
            continue;
        }
        vec3 at = sfeImpostorAt(impostor.layer, impostor.place, texels, frame, uv, lod);
        vec4 colour = textureLod(sfeImpostorColour, at, lod);
        float share = weight * colour.a;
        covered += share;
        albedo += weight * colour.rgb;
        shape += weight * textureLod(sfeImpostorShape, at, lod);
        if (share > most) {
            most = share;
            mostCover = colour.a;
            mostAt = at;
        }
    }
    // As often as it is covered, by noise: in the view's, turned each frame for the resolve (sfeResolvedNoise); in a
    // light's map, which no resolve puts together, a still one.
#if defined(SFE_IMPOSTOR_CASCADE) || defined(SFE_IMPOSTOR_POINT)
    float stop = sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u);
#else
    float stop = sfeResolvedNoise(gl_FragCoord.xy, SFE_JITTER);
#endif
    if (covered <= stop || covered <= 1e-4) {
        discard;
    }
    float own = 1.0 / covered;
    vec3 point = p + impostor.centre;
    // The part most of the texel is, from the frame most of it comes from, and its material.
    int level = int(floor(lod));
    ivec2 texel = ivec2(mostAt.xy * vec2(textureSize(sfeImpostorSurface, level).xy));
    uint part = uint(texelFetch(sfeImpostorSurface, ivec3(texel, int(mostAt.z)), level).a * 255.0 + 0.5);
    // The roughness, the metalness and the openness: the same frame's alone.
    vec3 surface = textureLod(sfeImpostorSurface, mostAt, lod).rgb / max(mostCover, 1.0 / 255.0);
    SfeTreeShape s = sfeTreeShapes[vIds.y];
    uint material = sfeTreeParts[s.firstPart + min(part, max(s.partCount, 1u) - 1u)].material;

    vec4 clip = vToClip * vec4(point, 1.0) + vSwayClip;
#if defined(SFE_IMPOSTOR_CASCADE)
    float z = clip.z / clip.w;
    if (params.nearOnly < 0.5) {
        z = max(z, -1.0);
    }
    gl_FragDepth = clamp(max(z * 0.5 + 0.5, gl_FragCoord.z), 0.0, 1.0);
    // Its leaves' holes in the sun's map, at the hit's place across the light (cascadeShadowMap_csm.vs's vAcross).
    vec3 world = (vToWorld * vec4(point, 1.0)).xyz;
    vec2 across = vec2(dot(world, vLightX), dot(world, vLightY));
    if (sfeLeafHole(sfeMaterials[material].mapMask, across, params.leafLight)) {
        discard;
    }
#elif defined(SFE_IMPOSTOR_POINT)
    gl_FragDepth = clamp(max(clip.z / clip.w * 0.5 + 0.5, gl_FragCoord.z), 0.0, 1.0);
#else
    SFE_SCENE_CLIP(clip);
    gl_FragDepth = clamp(min(clip.z / clip.w, gl_FragCoord.z), 0.0, 1.0);
    SfeMaterial m = sfeMaterials[material];
    vec3 n = shape.xyz * own * 2.0 - 1.0;
    vec3 restNormal = dot(n, n) > 1e-8 ? normalize(n) : -d;
    vec3 N = sfeTreeNormalToWorld(vToWorld, restNormal);
    bool cutout = m.alphaCutoff > 0.0;
    // The application's look over it, as over the triangles' surface: the colour, the normal, the roughness and the
    // metalness as its frames hold them, a cut-out keeping its own normal and floored at its roughness after.
    // Where on the model it is as the triangles' vertex gives it (sfe_gbuffer_vertex.glsl): in world metres from the
    // copy's origin, and in the copy's own space at rest, with its normal there.
    FragPos = (vToWorld * vec4(point, 1.0)).xyz;
    vSurface = mat3(vToWorld) * point;
    vRest = point;
    vRestNormal = gl_FrontFacing ? restNormal : -restNormal;
    vec3 T = normalize(cross(abs(N.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), N));
    TBN = mat3(T, cross(N, T), N);
    vPiece = sfeHash12(vec2(float(vIds.x & 0xFFFFu), float(vIds.x >> 16u)));
    uint owner = vIds.x;
#if !defined(SFE_NO_WORDS)
    bool worded = sfeTreeWorded(owner) && 2u * owner + 1u < uint(sfeEntityWords.length());
    vWords = worded ? sfeEntityWords[2u * owner] : uvec4(0u);
    vWordsMore = worded ? sfeEntityWords[2u * owner + 1u] : uvec4(0u);
#endif
    float open = clamp(surface.b, 0.0, 1.0);
    sfeSurfaceOcclusion = open;
    sfeSurfaceMaterial = material;
    vec3 linAlb = albedo * own;
    vec3 Nw = N;
    float roughness = clamp(surface.r, 0.0, 1.0);
    float metallic = clamp(surface.g, 0.0, 1.0);
    sfeUserSurface(linAlb, Nw, roughness, metallic);
    if (cutout) {
        Nw = N;
        metallic = 0.0;
    }
    float specF = cutout ? min(m.specFactor, 0.18) : m.specFactor;
    float coat = 0.0;
    sfeUserSurfaceLate(roughness, metallic, specF, coat);
    if (cutout) {
        roughness = max(roughness, 0.78);
    }
    uint maps = uint(m.mapMask + 0.5);
    float lastChannel = cutout && m.clearcoat < 0.01 ? ((maps & 256u) == 0u ? kSfeTranslucentFoliage : sfeBodyThrough(0.0))
        : clamp(m.clearcoatRough, 0.04, 1.0);
    gMaterial = sfeGBufferMaterial(clamp(metallic, 0.0, 1.0), clamp(specF, 0.0, 1.0), clamp(coat, 0.0, 1.0), lastChannel);
    gNormal = vec4(Nw, (1.0 - gl_FragDepth) * clip.w);
    gAlbedoSpec = vec4(linAlb, clamp(roughness, 0.04, 1.0));
    // What it is, at a look (Params Geometry/showVoxels): an impostor green.
    if (vIds.z != 0u) {
        gAlbedoSpec.rgb = vec3(0.1, 0.75, 0.15);
    }
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 1.0 - open);
    gEmissive = vec4(0.0);
#endif
}
