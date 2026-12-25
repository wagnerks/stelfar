#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_user_dissolve.glsl"
#define SFE_TREE_SET 1
#define SFE_TREE_OUT readonly
#include "sfe_scene_tree.glsl"
#include "sfe_voxel.glsl"
// A brick of the scene's voxels (voxel.vs): the eye's ray walked through its voxels from where it meets its box, each it
// crosses seen as sfe_voxel.glsl says -- a sheet's piece of plane, else the box as opaque as its covers along the ray --,
// the first to stop the ray taken: each stops it as often as it is opaque, by noise that differs from voxel to voxel (so
// the light through a crown is what the voxels let through, sfe_voxel.glsl's rule, over the pixels and the frames). The
// depth is the hit's, never nearer than the face drawn: the depth test before the shader still holds.
//
// A voxel of a dissolving part (SfeMaterial::dissolve, a plant going bare) goes where its key is under it, as its triangles'
// pieces do, unless the application keeps its colour (sfe_user_dissolve.glsl). In the G-buffer the application has its
// say over the surface as over the triangles' (sfe_user_surface.glsl), a surface with no maps.

layout(location = 0) in vec3 vVoxel;
layout(location = 1) flat in vec4 vEye;
layout(location = 2) flat in uvec4 vBrick;
layout(location = 3) flat in uvec4 vOwner;
layout(location = 4) flat in mat4 vToClip;
layout(location = 8) flat in mat4 vToWorld;

#if defined(SFE_VOXEL_CASCADE)
#include "sfe_cascade_push.glsl"
layout(depth_greater) out float gl_FragDepth;
#elif defined(SFE_VOXEL_POINT)
layout(depth_greater) out float gl_FragDepth;
#else
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(location = 12) in vec4 vClip;
layout(location = 13) in vec4 vPrevClip;
layout(location = 14) flat in vec4 vGrid;
// The copies' transforms (sfe_scene.glsl): a cell's voxel is put back in the space of the copy it was made of.
#include "sfe_scene.glsl"
// The scene's depth is reversed: a hit behind the face is nearer 0.
layout(depth_less) out float gl_FragDepth;
layout(location = 0) out vec4 gMaterial;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedoSpec;
layout(location = 3) out vec4 gVelocity;
layout(location = 4) out vec4 gEmissive;
#endif

// The copy a voxel is of: the brick's copy, or the cell's source it names; kSfeTreeNone for one past its sources.
uint sfeVoxelOwner(SfeTreeVoxel voxel) {
    if (vOwner.x == 0u) {
        return vOwner.y;
    }
    return voxel.source < 65535u ? sfeTreeCellSources[vOwner.y + voxel.source] : kSfeTreeNone;
}
uint sfeVoxelMaterial(uint object, uint part) {
    uint shape = object == kSfeTreeNone ? kSfeTreeNone : sfeTreeShapeOf(object);
    if (shape == kSfeTreeNone) {
        return 0u;
    }
    SfeTreeShape s = sfeTreeShapes[shape];
    return sfeTreeParts[s.firstPart + min(part, max(s.partCount, 1u) - 1u)].material;
}

// A number for each voxel, the same in every frame and every view: which of its pixels it stops, and whether it is gone.
// Of its place in its pool and the brick's owner word (vOwner.y), so that copies sharing their model's voxels differ.
uint sfeVoxelKey(uint voxel, uint owner) {
    uvec3 v = uvec3(voxel, owner, 0x9E3779B9u);
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    return v.x;
}

#if !defined(SFE_VOXEL_CASCADE) && !defined(SFE_VOXEL_POINT)
// Each copy's words by its id (EntityUser, binding 37 of the frame's set, as sfe_gbuffer_vertex.glsl reads them): those of
// the copy a voxel is of, set at the hit (sfe_words.glsl) for the application's hook.
// In the variant drawn for the bricks of copies with no words of their own (SFE_NO_WORDS: the bricks' list's first part,
// sfe_scene_tree.glsl's TreeBricks) they are 0s, and the hook's code for the kinds that write them is left out.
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
#include "sfe_surface_steps.glsl"
float sfeSurfaceOcclusion;
uint sfeSurfaceMaterial;
#define pc sfeMaterials[sfeSurfaceMaterial]
#include "sfe_user_surface.glsl"
#endif

void main() {
    // The ray through the brick's voxels: from the face's point, away from the eye.
    vec3 d = vEye.w > 0.5 ? vVoxel - vEye.xyz : vEye.xyz;
    if (dot(d, d) < 1e-20) {
        discard;
    }
    d = normalize(d);
    uvec3 least = uvec3(vBrick.w & 7u, (vBrick.w >> 3u) & 7u, (vBrick.w >> 6u) & 7u);
    uvec3 most = uvec3((vBrick.w >> 9u) & 7u, (vBrick.w >> 12u) & 7u, (vBrick.w >> 15u) & 7u);
    ivec3 cell = clamp(ivec3(floor(vVoxel + d * 1e-3)), ivec3(least), ivec3(most));
    ivec3 stepTo = ivec3(sign(d));
    vec3 delta = vec3(abs(d.x) > 1e-9 ? 1.0 / abs(d.x) : 1e30, abs(d.y) > 1e-9 ? 1.0 / abs(d.y) : 1e30, abs(d.z) > 1e-9 ? 1.0 / abs(d.z) : 1e30);
    vec3 next;
    for (int a = 0; a < 3; ++a) {
        next[a] = stepTo[a] == 0 ? 1e30 : ((float(cell[a]) + (stepTo[a] > 0 ? 1.0 : 0.0)) - vVoxel[a]) / d[a];
    }
    // In the view's, turned each frame for the resolve (sfeResolvedNoise); in a light's map, which no resolve puts
    // together, a still one.
#if defined(SFE_VOXEL_CASCADE) || defined(SFE_VOXEL_POINT)
    float noise = sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u);
#else
    float noise = sfeResolvedNoise(gl_FragCoord.xy, SFE_JITTER);
#endif
    float entered = 0.0;
    bool hit = false;
    float hitAt = 0.0;
    SfeTreeVoxel voxel;
    uint material = 0u;
    float piece = 0.0;
    for (int s = 0; s < 12; ++s) {
        uint bit = uint(cell.x) + 4u * uint(cell.y) + 16u * uint(cell.z);
        if (sfeTreeBrickHas(vBrick.yz, bit)) {
            uint index = vBrick.x + sfeTreeBrickRank(vBrick.yz, bit);
            SfeTreeVoxel v = sfeTreeVoxelOf(vOwner.x == 0u ? sfeTreeModelVoxels[index] : sfeTreeCellVoxels[index]);
            uint key = sfeVoxelKey(index, vOwner.y);
            vec3 centre = vec3(cell) + 0.5;
            float alpha = 0.0;
            float at = entered;
            if (sfeVoxelIsSheet(v.cover.x, v.cover.y, v.cover.z, v.normal.x, v.normal.y, v.normal.z, v.agreement)) {
                float offset = sfeVoxelPlaneOffset(v.plane);
                float nd = dot(v.normal, d);
                if (abs(nd) > 1e-6) {
                    float t = (offset - dot(v.normal, vVoxel - centre)) / nd;
                    vec3 q = vVoxel + d * t - centre;
                    if (sfeVoxelSheetHolds(q.x, q.y, q.z)) {
                        alpha = sfeVoxelSheetAlpha(v.cover.x, v.cover.y, v.cover.z, v.normal.x, v.normal.y, v.normal.z, offset);
                        at = max(t, 0.0);
                    }
                }
            }
            else {
                alpha = sfeVoxelOpacity(v.cover.x, v.cover.y, v.cover.z, d.x, d.y, d.z);
            }
            // Its own share of the noise: one voxel's pixels are not the next one's. Whose it is and its material only for
            // one that stops the ray: most it crosses do not.
            if (alpha > fract(noise + float(key >> 8u) / 16777216.0)) {
                uint mat = sfeVoxelMaterial(sfeVoxelOwner(v), v.part);
                bool gone = false;
                // Its part going bare: gone with the pieces under the share, or kept in the colour the application gives it.
                if (sfeMaterials[mat].alphaCutoff > 0.0 && float(key >> 8u) / 16777216.0 < sfeMaterials[mat].dissolve) {
                    vec3 linear = pow(v.albedo, vec3(2.2));
                    if (sfeUserDissolveKeeps(linear)) {
                        v.albedo = pow(sfeUserDissolved(linear), vec3(1.0 / 2.2));
                    }
                    else {
                        gone = true;
                    }
                }
                if (!gone) {
                    hit = true;
                    hitAt = at;
                    voxel = v;
                    material = mat;
                    piece = float(key >> 8u) / 16777216.0;
                    break;
                }
            }
        }
        int axis = next.x < next.y ? (next.x < next.z ? 0 : 2) : (next.y < next.z ? 1 : 2);
        // The axis crossed as a mask: a vector's part written by an index worked out here is one Direct3D 11's
        // compiler cannot write (X3500).
        bvec3 crossed = equal(ivec3(axis), ivec3(0, 1, 2));
        entered = next[axis];
        cell += ivec3(crossed) * stepTo;
        if (cell[axis] < int(least[axis]) || cell[axis] > int(most[axis])) {
            break;
        }
        next = mix(next, next + delta, crossed);
    }
    if (!hit) {
        discard;
    }
    vec3 point = vVoxel + d * hitAt;
    vec4 clip = vToClip * vec4(point, 1.0);
#if defined(SFE_VOXEL_CASCADE)
    float z = clip.z / clip.w;
    if (params.nearOnly < 0.5) {
        z = max(z, -1.0);
    }
    gl_FragDepth = clamp(max(z * 0.5 + 0.5, gl_FragCoord.z), 0.0, 1.0);
    vec3 world = (vToWorld * vec4(point, 1.0)).xyz;
    // Its thin sheets' holes in the sun's map, at the hit's place across the light (cascadeShadowMap_csm.vs's vAcross).
    mat4 light = vToClip * inverse(vToWorld);
    vec2 across = vec2(dot(world, normalize(vec3(light[0][0], light[1][0], light[2][0]))), dot(world, normalize(vec3(light[0][1], light[1][1], light[2][1]))));
    if (sfeLightHole(sfeMaterials[material].mapMask, across, params.thinLight)) {
        discard;
    }
#elif defined(SFE_VOXEL_POINT)
    gl_FragDepth = clamp(max(clip.z / clip.w * 0.5 + 0.5, gl_FragCoord.z), 0.0, 1.0);
#else
    SFE_SCENE_CLIP(clip);
    gl_FragDepth = clamp(min(clip.z / clip.w, gl_FragCoord.z), 0.0, 1.0);
    SfeMaterial m = sfeMaterials[material];
    // Its normal toward the eye where it is seen from both sides, and turned into the world.
    vec3 n = voxel.normal;
    if (voxel.twoSided && dot(n, d) > 0.0) {
        n = -n;
    }
    vec3 N = sfeTreeNormalToWorld(vToWorld, n);
    bool cutout = m.alphaCutoff > 0.0;
    // The application's look over it, as over the triangles' surface: the colour, the normal, the roughness and the
    // metalness as the voxel has them, a cut-out keeping its own normal and floored at its roughness after.
    FragPos = (vToWorld * vec4(point, 1.0)).xyz;
    // Where on the model it is as the triangles' vertex gives it (sfe_gbuffer_vertex.glsl): in world metres from the
    // copy's origin, and in the copy's own space at rest, with its normal there. A copy's voxels are laid in its space; a
    // cell's in the world, each put back in the space of the copy it was made of (none: the world's, from its origin).
    uint owner = sfeVoxelOwner(voxel);
    vec3 grid = point * vGrid.w + vGrid.xyz;
    vec3 restNormal = normalize(n);
    vRest = grid;
    vSurface = grid;
    if (vOwner.x == 0u) {
        vSurface = mat3(model[vOwner.y]) * grid;
    }
    else if (owner != kSfeTreeNone) {
        mat4 copy = model[owner];
        mat3 turn = mat3(copy);
        vSurface = grid - copy[3].xyz;
        vRest = inverse(turn) * vSurface;
        restNormal = normalize(transpose(turn) * n);
    }
    vRestNormal = gl_FrontFacing ? restNormal : -restNormal;
    vec3 T = normalize(cross(abs(N.y) < 0.99 ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0), N));
    TBN = mat3(T, cross(N, T), N);
    sfeTakeSteps(dFdx(FragPos), dFdy(FragPos));
    vPiece = piece;
#if !defined(SFE_NO_WORDS)
    bool worded = owner != kSfeTreeNone && sfeTreeWorded(owner) && 2u * owner + 1u < uint(sfeEntityWords.length());
    vWords = worded ? sfeEntityWords[2u * owner] : uvec4(0u);
    vWordsMore = worded ? sfeEntityWords[2u * owner + 1u] : uvec4(0u);
#endif
    sfeSurfaceOcclusion = voxel.occlusion;
    sfeSurfaceMaterial = material;
    vec3 linAlb = pow(voxel.albedo, vec3(2.2));
    vec3 Nw = N;
    float roughness = voxel.roughness;
    float metallic = voxel.metalness;
    sfeUserSurface(linAlb, Nw, roughness, metallic);
    if (cutout) {
        Nw = N;
    }
    float specF = m.specFactor;
    float coat = 0.0;
    sfeUserSurfaceLate(roughness, metallic, specF, coat);
    uint maps = uint(m.mapMask + 0.5);
    const bool thin = m.clearcoat < 0.01 && (maps & 16u) != 0u;
    // A solid body (bit 256, no cut-out) has no thickness map here: as thick as it gets, nothing comes through it.
    const float thick = (maps & 256u) != 0u && m.alphaCutoff <= 0.0 ? 1.0 : 0.0;
    float lastChannel = m.clearcoat < 0.01 ? sfeThrough(m.relief2.x, thick) : clamp(m.clearcoatRough, 0.04, 1.0);
    gMaterial = sfeGBufferMaterial(metallic, specF, thin ? kSfeShadeThin : kSfeShadeLit, coat, lastChannel);
    gNormal = vec4(Nw, (1.0 - gl_FragDepth) * clip.w);
    gAlbedoSpec = vec4(linAlb, clamp(roughness, 0.04, 1.0));
    // What it is, at a look (Params Geometry/showVoxels): a copy's own voxels blue, a cell's orange, every other level of
    // them (by the voxels' edge, in octaves) darker.
    if (vOwner.z != 0u) {
        vec3 tint = vOwner.x == 0u ? vec3(0.08, 0.25, 0.9) : vec3(0.9, 0.35, 0.05);
        int octave = int(floor(log2(max(uintBitsToFloat(vOwner.w), 1e-6)) + 0.5));
        gAlbedoSpec.rgb = tint * ((octave & 1) == 0 ? 1.0 : 0.45);
    }
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 1.0 - voxel.occlusion);
    // A fill with no picture of its own is its shade in its own colour far as near; nothing else of its own light, which
    // a voxel has no picture to read.
    gEmissive = (maps & kSfeOwnColourFill) != 0u ? sfeGBufferOwnFill(vec3(m.emissiveR, m.emissiveG, m.emissiveB), linAlb) : vec4(0.0);
#endif
}
