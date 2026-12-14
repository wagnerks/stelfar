#version 450 core
#include "sfe.glsl"
// One invocation per batch (all instances of one mesh in one draw group). It walks its own instances
// in order and packs the visible ones at the start of its range, so no two invocations share a write.
layout(local_size_x = 16) in;

layout(SFE_SET(0, 1), std430) readonly buffer modelMatrices {
    mat4 model[];
};

#include "sfe_gpu_meshes.glsl"
#include "sfe_lod.glsl"

struct SceneInstance {
    uint entity;
    uint mesh;
    uint material;
    uint boneOffset;
};
layout(SFE_SET(0, 27), std430) readonly buffer Instances {
    SceneInstance instances[];
};

struct Batch {
    uint firstInstance;
    uint instanceCount;
    uint mesh;
    // 1: a bin of the scene's tree, whose command the tree's walk writes; 2: a batch of a clustered group, its copies at
    // the mesh's own level, drawn by their clusters (sfe_clusters.glsl); 3: a clustered group's draw, whose command the
    // cluster pass writes (GpuScene::DrawGroup::clustered).
    uint _pad;
};
layout(SFE_SET(0, 28), std430) readonly buffer Batches {
    Batch batches[];
};

struct VisibleInstance {
    uint entity;
    uint material;
    uint boneOffset;
    uint _pad;
};
layout(SFE_SET(0, 29), std430) writeonly buffer Visible {
    VisibleInstance visible[];
};

struct DrawCommand {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
layout(SFE_SET(0, 30), std430) writeonly buffer Commands {
    DrawCommand commands[];
};

// mode 0: shapes are 6 planes (xyz normal, w distance), inside when dot(n, p) + w >= -radius.
// mode 1: shapes are spheres (xyz centre, w radius), visible when the bounds touch any of them.
// occlusion 0: no occlusion test. 1: only instances visible last frame, packed at the start of the batch's
// range. 2: everything else that passes the depth pyramid, packed at the end of the range with its commands
// after the first phase's, and each instance's visibility recorded for the next frame.
layout(SFE_SET(0, 31), std430) readonly buffer CullView {
    uint mode;
    uint shapeCount;
    uint batchCount;
    uint lodBias;
    vec4 shapes[16];
    mat4 viewProj;
    uint occlusion;
    uint depthWidth;  // the depth texture the pyramid was built from
    uint depthHeight;
    uint levels;
    uint levelOffsets[16];
    // xyz the player camera, w the pixels a unit of radius covers a unit away.
    vec4 lodOrigin;
    // A shadow cascade's texels per metre, 0 for other views, and the fewest texels a caster must span.
    float texelsPerMetre;
    float minTexels;
    // The ground's batches, groundFirst up to groundEnd (none outside the G-buffer list), and the metres from the
    // camera past which its chunks are drawn a level coarser than their size on screen asks for.
    uint groundFirst;
    uint groundEnd;
    float groundLodDistance;
    // The pixels on screen a coarser level may change, and as many texels in a shadow map.
    float lodPixels;
    // The widest a piece may look, as many pixels or texels, for a level that has none of it left.
    float lodLostPixels;
    // The camera's views': a copy fewer pixels across than this, on a screen 1080 lines high, is not drawn; 0 none.
    float leastPixels;
    // The square the ground is drawn dense over near the camera (TerrainPatch::square: xy its least x and z, z its side;
    // 0 none).
    vec4 groundSquare;
    // Not 0: the pixels each visible instance's bounds cover on a screen of screenWidth x screenHeight by viewProj grown into
    // screenBox (GpuScene::ScreenBox).
    uint screenMeasured;
    uint screenWidth;
    uint screenHeight;
    uint screenPad;
} view;

// Least x and y, most x and y of the pixels the visible instances cover, in the screen's pixels from its uv's origin (uv =
// ndc * 0.5 + 0.5, times the size); the application starts it with least past most.
layout(SFE_SET(0, 39), std430) buffer ScreenBox {
    uint screenBox[4];
};

// By the instance's entity: how far from the player's camera (lodOrigin) across the ground, x and z alone, from its
// transform's origin it is drawn; 0, or past the buffer's end, at any distance (GpuScene::place: a copy past it is a
// stand-in's, drawn by the same rule elsewhere, so exactly one of the two is drawn).
layout(SFE_SET(0, 34), std430) readonly buffer Reach {
    float reachOf[];
};

// Per instance slot: 1 when it passed the occlusion test last frame. A slot that changed owner can hold
// anything, which only decides the phase it is drawn in.
layout(SFE_SET(0, 32), std430) buffer LastVisible {
    uint lastVisible[];
};

// Level 0 is half the depth texture; each level halves the one before, down to 1x1.
layout(SFE_SET(0, 33), std430) readonly buffer Pyramid {
    float pyramid[];
};

// A skinned mesh with pose bounds (skinned = 2 + slot) reads them from the matrix `slot + 1` before its bones:
// column 0 xyz the minimum, column 1 the maximum, and a minimum above the maximum when nothing wrote them yet.
layout(SFE_SET(0, 2), std430) readonly buffer bonesMatrices {
    mat4 bones[];
};

// Without pose bounds, skinned bounds are inflated (sfeSkinnedInflated).

bool visibleInView(vec3 center, vec3 extents) {
    if (view.mode == 0u) {
        for (uint i = 0u; i < view.shapeCount; ++i) {
            vec3 n = view.shapes[i].xyz;
            float r = dot(extents, abs(n));
            if (dot(n, center) + view.shapes[i].w < -r) {
                return false;
            }
        }
        return true;
    }
    for (uint i = 0u; i < view.shapeCount; ++i) {
        vec3 d = max(abs(center - view.shapes[i].xyz) - extents, vec3(0.0));
        if (dot(d, d) <= view.shapes[i].w * view.shapes[i].w) {
            return true;
        }
    }
    return false;
}

// True when the box is certainly behind the depth pyramid. Boxes crossing the near plane are never occluded.
bool occluded(vec3 center, vec3 extents) {
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    float nearest = 1.0;
    for (int c = 0; c < 8; ++c) {
        vec3 corner = center + extents * vec3((c & 1) != 0 ? 1.0 : -1.0, (c & 2) != 0 ? 1.0 : -1.0, (c & 4) != 0 ? 1.0 : -1.0);
        precise vec4 clip = view.viewProj * vec4(corner, 1.0);
        if (clip.w <= 1e-4) {
            return false;
        }
        precise vec3 ndc = clip.xyz / clip.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        nearest = min(nearest, ndc.z);
    }
    precise float depth = nearest * 0.5 + 0.5;
    if (depth <= 0.0) {
        return false;
    }
    // Pixels the box covers, one wider on every side for the TAA jitter.
    vec2 size = vec2(view.depthWidth, view.depthHeight);
    ivec2 maxPixel = ivec2(size) - 1;
    ivec2 p0 = clamp(ivec2(floor((lo * 0.5 + 0.5) * size)) - 1, ivec2(0), maxPixel);
    ivec2 p1 = clamp(ivec2(floor((hi * 0.5 + 0.5) * size)) + 1, ivec2(0), maxPixel);
    // The level where the box spans at most two texels or so; a texel of level L covers 2^(L+1) pixels.
    int span = max(p1.x - p0.x, p1.y - p0.y) + 1;
    int level = clamp(int(ceil(log2(float(span)))) - 2, 0, int(view.levels) - 1);
    uint w = max(view.depthWidth >> 1, 1u);
    uint h = max(view.depthHeight >> 1, 1u);
    for (int l = 0; l < level; ++l) {
        w = max(w >> 1, 1u);
        h = max(h >> 1, 1u);
    }
    // Floor halving leaves the remainder to the last texel, so a pixel's texel is its index shifted, clamped.
    uint x0 = min(uint(p0.x) >> uint(level + 1), w - 1u);
    uint x1 = min(uint(p1.x) >> uint(level + 1), w - 1u);
    uint y0 = min(uint(p0.y) >> uint(level + 1), h - 1u);
    uint y1 = min(uint(p1.y) >> uint(level + 1), h - 1u);
    uint offset = view.levelOffsets[level];
    float farthest = 0.0;
    for (uint y = y0; y <= y1; ++y) {
        for (uint x = x0; x <= x1; ++x) {
            farthest = max(farthest, pyramid[offset + y * w + x]);
        }
    }
    return depth > farthest;
}

// The box's pixels grown into screenBox; a box reaching behind the eye covers the whole screen.
void coverScreen(vec3 center, vec3 extents) {
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    for (int c = 0; c < 8; ++c) {
        vec3 corner = center + extents * vec3((c & 1) != 0 ? 1.0 : -1.0, (c & 2) != 0 ? 1.0 : -1.0, (c & 4) != 0 ? 1.0 : -1.0);
        vec4 clip = view.viewProj * vec4(corner, 1.0);
        if (clip.w <= 1e-4) {
            lo = vec2(-1.0);
            hi = vec2(1.0);
            break;
        }
        lo = min(lo, clip.xy / clip.w);
        hi = max(hi, clip.xy / clip.w);
    }
    vec2 size = vec2(view.screenWidth, view.screenHeight);
    uvec2 least = uvec2(floor((clamp(lo, -1.0, 1.0) * 0.5 + 0.5) * size));
    uvec2 most = uvec2(ceil((clamp(hi, -1.0, 1.0) * 0.5 + 0.5) * size));
    atomicMin(screenBox[0], least.x);
    atomicMin(screenBox[1], least.y);
    atomicMax(screenBox[2], most.x);
    atomicMax(screenBox[3], most.y);
}

// A batch's instances (GpuScene::kMaxBatchInstances at most, but the glass's) given to its draw nearest the player's
// camera first, so the near ones hide the far before these are shaded: kept here, ordered, then written.
#define SFE_SORTED_MOST 16u
VisibleInstance sortedOut[SFE_SORTED_MOST];
float sortedKey[SFE_SORTED_MOST];

void main() {
    uint b = gl_GlobalInvocationID.x;
    if (b >= view.batchCount) {
        return;
    }
    Batch batch = batches[b];
    // A bin of the scene's tree (_pad 1, SceneCopies) or a clustered group's draw (3): its command is the tree's walk's
    // (scene_bins.cs) or the cluster pass's (cluster_draws.cs), which run after this and write it again; none drawn where
    // none does.
    if (batch._pad == 1u || batch._pad == 3u) {
        commands[view.occlusion == 2u ? view.batchCount + b : b] = DrawCommand(0u, 0u, 0u, 0, 0u);
        return;
    }
    GpuMesh mesh = meshes[batch.mesh];
    vec3 meshCenter = (mesh.boundsMin + mesh.boundsMax) * 0.5;
    vec3 meshExtents = (mesh.boundsMax - mesh.boundsMin) * 0.5;

    uint count = 0u;
    bool sorts = batch.instanceCount <= SFE_SORTED_MOST;
    for (uint i = 0u; i < batch.instanceCount; ++i) {
        uint slot = batch.firstInstance + i;
        SceneInstance instance = instances[slot];
        mat4 m = model[instance.entity];
        vec3 localCenter = meshCenter;
        vec3 localExtents = meshExtents;
        bool inflate = mesh.skinned != 0u;
        if (mesh.skinned >= 2u && instance.boneOffset >= mesh.skinned - 1u) {
            mat4 pose = bones[instance.boneOffset - (mesh.skinned - 1u)];
            if (pose[0].x <= pose[1].x) {
                localCenter = (pose[0].xyz + pose[1].xyz) * 0.5;
                localExtents = (pose[1].xyz - pose[0].xyz) * 0.5;
                inflate = false;
            }
        }
        vec3 center = (m * vec4(localCenter, 1.0)).xyz;
        vec3 extents = abs(m[0].xyz) * localExtents.x + abs(m[1].xyz) * localExtents.y + abs(m[2].xyz) * localExtents.z;
        if (inflate) {
            extents = sfeSkinnedInflated(extents);
        }
        // The mesh table holds one entry per level and the scene registers the instance once under each, so
        // every batch is asked whether this instance belongs to it at this distance and exactly one says yes.
        bool draw = visibleInView(center, extents);
        if (instance.entity < uint(reachOf.length())) {
            float reach = reachOf[instance.entity];
            vec2 across = m[3].xz - view.lodOrigin.xz;
            draw = draw && (reach <= 0.0 || dot(across, across) <= reach * reach);
        }
        float radius = length(extents);
        // In a shadow map a caster covers texels, not pixels: one smaller than a texel leaves the map as it is.
        float texels = radius * view.texelsPerMetre;
        if (view.texelsPerMetre > 0.0 && texels < view.minTexels) {
            draw = false;
        }
        // On the camera's views a copy a speck across, seen from its nearest point, is left out: it would cost its whole
        // mesh's vertices for a pixel or two.
        if (view.leastPixels > 0.0) {
            float nearest = length(center - view.lodOrigin.xyz) - radius;
            draw = draw && (nearest <= 0.0 || 2.0 * radius * view.lodOrigin.w >= view.leastPixels * nearest);
        }
        // A clustered group's copy is drawn at the mesh's own level: its clusters pick their detail (cluster_walk.cs).
        if (mesh.lodCount > 1u && batch._pad != 2u) {
            float distance = max(length(center - view.lodOrigin.xyz), 1e-3);
            // A level is drawn once what it changes is under lodPixels, the player's pixels or a cascade's texels, and
            // what it has lost altogether under lodLostPixels (sfe_lod.glsl, the rule a pass drawing its own instances
            // takes too).
            float allowed = sfeLodAllowed(view.lodPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
            float allowedLost = sfeLodAllowed(view.lodLostPixels, view.lodBias, radius, view.lodOrigin.w, distance, view.texelsPerMetre);
            uint level = sfeLodLevel(mesh.lodErrors, mesh.lodLost, mesh.lodCount, allowed, allowedLost);
            // A far ground chunk is still large on screen, but seen nearly edge on its triangles are slivers a pixel
            // or two high, shaded mostly for nothing: past the distance it keeps about half of them.
            if (b >= view.groundFirst && b < view.groundEnd && distance > view.groundLodDistance) {
                level = min(level + 1u, mesh.lodCount - 1u);
            }
            // A ground chunk reaching into the square the ground is drawn dense over is drawn whole: that ground hides
            // the mesh by putting its vertices inside the square under it, which takes the mesh's own vertices. A coarser
            // level's large triangles -- flat ground's, whose levels lose nothing -- half under and half over stood up
            // out of it and fell away past it.
            if (b >= view.groundFirst && b < view.groundEnd && view.groundSquare.z > 0.0) {
                vec2 least = view.groundSquare.xy - extents.xz;
                vec2 most = view.groundSquare.xy + view.groundSquare.zz + extents.xz;
                if (all(greaterThanEqual(center.xz, least)) && all(lessThanEqual(center.xz, most))) {
                    level = 0u;
                }
            }
            // No finer than its chain holds on the device: the finest it has, whole, till the one asked for is there
            // (MeshStreaming); none where it holds none (lodHeld is its levels' count then, which no level's index is).
            level = max(level, mesh.lodHeld);
            draw = draw && level == mesh.lodIndex;
        }
        if (view.occlusion == 1u) {
            draw = draw && lastVisible[slot] == 1u;
        }
        else if (view.occlusion == 2u) {
            bool seen = draw && !occluded(center, extents);
            // Drawn in the first phase already when it was visible last frame.
            draw = seen && lastVisible[slot] != 1u;
            lastVisible[slot] = seen ? 1u : 0u;
        }
        if (draw) {
            if (view.screenMeasured != 0u) {
                coverScreen(center, extents);
            }
            VisibleInstance shown = VisibleInstance(instance.entity, instance.material, instance.boneOffset, 0u);
            if (sorts) {
                vec3 away = center - view.lodOrigin.xyz;
                float key = dot(away, away);
                uint k = count;
                while (k > 0u && sortedKey[k - 1u] > key) {
                    sortedKey[k] = sortedKey[k - 1u];
                    sortedOut[k] = sortedOut[k - 1u];
                    --k;
                }
                sortedKey[k] = key;
                sortedOut[k] = shown;
            }
            else {
                uint target = view.occlusion == 2u ? batch.firstInstance + batch.instanceCount - 1u - count : batch.firstInstance + count;
                visible[target] = shown;
            }
            ++count;
        }
    }
    if (sorts) {
        // The second phase's draws sit at the batch's end (its command below), in the same order.
        uint first = view.occlusion == 2u ? batch.firstInstance + batch.instanceCount - count : batch.firstInstance;
        for (uint k = 0u; k < count; ++k) {
            visible[first + k] = sortedOut[k];
        }
    }

    if (view.occlusion == 2u) {
        commands[view.batchCount + b] = DrawCommand(mesh.indexCount, count, mesh.firstIndex, int(mesh.firstVertex), batch.firstInstance + batch.instanceCount - count);
    }
    else {
        commands[b] = DrawCommand(mesh.indexCount, count, mesh.firstIndex, int(mesh.firstVertex), batch.firstInstance);
    }
}
