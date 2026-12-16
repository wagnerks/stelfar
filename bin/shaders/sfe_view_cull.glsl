#ifndef SFE_VIEW_CULL_GLSL
#define SFE_VIEW_CULL_GLSL
#include "sfe_shared.glsl"
// A view's cull as every pass that culls for a view reads it: the copies drawn one by one (gpu_cull.cs), the glass
// (gpu_glass.cs), the scene's tree (sfe_scene_walk.glsl) and the clusters (sfe_clusters.glsl). The view (SfeCullView, which
// GpuScene fills: GpuScene.h is its C++ home), the depth pyramid, and the tests a box or a sphere is put to, each by the
// rule of sfe_scene_cull.glsl, whose text the CPU's walk of the tree (SceneTree::walk) is compiled from too: a test is
// written once, here, for every one of them. Included after sfe.glsl.

// The most planes or spheres a view is cut by.
const uint kSfeViewShapes = 16u;

// mode 0: shapes are planes (xyz the normal pointing in, w the distance), inside where dot(n, p) + w >= 0.
// mode 1: shapes are spheres (xyz the centre, w the radius), seen where a box touches any of them.
// occlusion 0: no test against the depth pyramid. 1: the first phase, the copies seen last frame. 2: the second, everything
// else the pyramid of the first's depth does not hide.
struct SfeCullView {
    uint mode;
    uint shapeCount;
    uint batchCount;
    uint lodBias;
    vec4 shapes[kSfeViewShapes];
    mat4 viewProj;
    uint occlusion;
    // The view's depth pyramid (Pyramid): the depth texture it was made of and its levels, wherever the view has one.
    uint depthWidth;
    uint depthHeight;
    uint levels;
    uint levelOffsets[16];
    // xyz the player camera, w the pixels a unit of radius covers a unit away.
    vec4 lodOrigin;
    // A shadow cascade's texels per metre, 0 for other views, and the fewest texels a caster must span.
    float texelsPerMetre;
    float minTexels;
    // The copy the dense patch is drawn over (TerrainPatch::host; the G-buffer's alone, sfePatchHostWhole), and the metres
    // from the camera past which the ground's chunks (kSfeBatchGround, the G-buffer's alone) are drawn a level coarser
    // than their size on screen asks for.
    uint patchHost SFE_INIT(0xFFFFFFFFu);
    uint patchPad;
    float groundLodDistance;
    // The pixels on screen a coarser level may change, and as many texels in a shadow map.
    float lodPixels SFE_INIT(2.f);
    // The widest a piece may look, as many pixels or texels, for a level that has none of it left.
    float lodLostPixels SFE_INIT(1.f);
    // The camera's views': a copy fewer pixels across than this, on a screen 1080 lines high, is not drawn; 0 none.
    float leastPixels;
    // The square the dense patch is drawn over (TerrainPatch::square: xy its least x and z, z its side; 0 none).
    vec4 patchSquare;
    // Not 0: the pixels each visible instance's bounds cover on a screen of screenWidth x screenHeight by viewProj grown into
    // screenBox (GpuScene::ScreenBox).
    uint screenMeasured;
    uint screenWidth;
    uint screenHeight;
    uint screenPad;
};

#ifndef SFE_SHARED_TYPES
#include "sfe_scene_cull.glsl"

layout(SFE_SET(0, 31), std430) readonly buffer CullView {
    SfeCullView view;
};

// Level 0 is half the depth texture; each level halves the one before, down to 1x1, laid one after another from
// levelOffsets (GpuScene::buildDepthPyramid).
layout(SFE_SET(0, 33), std430) readonly buffer Pyramid {
    float pyramid[];
};

// Whether a box (centre c, half extents e) lies in the view's planes, or touches one of its spheres.
bool sfeViewBoxSeen(vec3 c, vec3 e) {
    uint count = min(view.shapeCount, 16u);
    if (view.mode == 0u) {
        for (uint i = 0u; i < count; ++i) {
            vec4 s = view.shapes[i];
            if (sfeSceneOutsidePlane(c.x, c.y, c.z, e.x, e.y, e.z, s.x, s.y, s.z, s.w)) {
                return false;
            }
        }
        return true;
    }
    for (uint i = 0u; i < count; ++i) {
        vec4 s = view.shapes[i];
        if (sfeSceneTouchesSphere(c.x, c.y, c.z, e.x, e.y, e.z, s.x, s.y, s.z, s.w)) {
            return true;
        }
    }
    return false;
}

// Whether a sphere (centre c, radius r) lies in the view's planes, or touches one of its spheres.
bool sfeViewSphereSeen(vec3 c, float r) {
    uint count = min(view.shapeCount, 16u);
    if (view.mode == 0u) {
        for (uint i = 0u; i < count; ++i) {
            vec4 s = view.shapes[i];
            if (sfeSceneSphereOutsidePlane(c.x, c.y, c.z, r, s.x, s.y, s.z, s.w)) {
                return false;
            }
        }
        return true;
    }
    for (uint i = 0u; i < count; ++i) {
        vec4 s = view.shapes[i];
        if (sfeSceneTouchesSphere(c.x, c.y, c.z, 0.0, 0.0, 0.0, s.x, s.y, s.z, s.w + r)) {
            return true;
        }
    }
    return false;
}

// Whether a copy whose origin stands at `origin` is in its reach of the player's camera (0: any distance).
bool sfeViewInReach(vec3 origin, float reach) {
    return sfeSceneInReach(origin.x, origin.z, reach, view.lodOrigin.x, view.lodOrigin.z);
}

// Whether something of `radius` spans enough of a shadow map's texels to change it (any size in other views).
bool sfeViewLargeEnough(float radius) {
    return sfeSceneLargeEnough(radius, view.texelsPerMetre, view.minTexels);
}

// Whether something of `radius` anywhere in the box (centre c, half extents e) spans the camera's least pixels, seen from
// the box's nearest point to the eye: a copy, or a cell whose largest copy, a speck even there is left out.
bool sfeViewSeenAcross(float radius, vec3 c, vec3 e) {
    float nearest = sfeSceneBoxDistance(c.x, c.y, c.z, e.x, e.y, e.z, view.lodOrigin.x, view.lodOrigin.y, view.lodOrigin.z);
    return sfeSceneSeenAcross(radius, nearest, view.lodOrigin.w, view.leastPixels);
}

// Whether a box (centre c, half extents e) lies wholly behind the view's depth pyramid seen by `pyramidViewProj`, the matrix
// the pyramid was made by. A box reaching the near plane, or a view without a pyramid, is never hidden.
bool sfeViewOccluded(mat4 pyramidViewProj, vec3 c, vec3 e) {
    if (view.levels == 0u) {
        return false;
    }
    vec2 lo = vec2(1.0);
    vec2 hi = vec2(-1.0);
    float nearest = 1.0;
    for (int k = 0; k < 8; ++k) {
        vec3 corner = c + e * vec3((k & 1) != 0 ? 1.0 : -1.0, (k & 2) != 0 ? 1.0 : -1.0, (k & 4) != 0 ? 1.0 : -1.0);
        precise vec4 clip = pyramidViewProj * vec4(corner, 1.0);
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
#endif
#endif
