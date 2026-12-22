#ifndef SFE_SCENE_CULL_GLSL
#define SFE_SCENE_CULL_GLSL
// Which of the scene's copies a view takes, and which cells of the scene's tree (renderModule/SceneTree.h) it walks into: one
// text for the GPU's walk of the tree and for C++ (renderModule/SceneCullRule.h), whose walk on the CPU (SceneTree::walk) is
// the one the GPU's is checked against, so the two cannot part; every other pass that culls for a view takes its tests from
// here as well, through sfe_view_cull.glsl. Written in what GLSL and C++ share, as sfe_lod.glsl: scalars,
// uint, bool, f-suffixed literals, no vectors and no includes; every function SFE_SCENE_FN, which C++ makes inline.
//
// A copy is taken when every test below takes it; a cell is walked into when every test takes the cell, each with what it
// holds for all of its copies: its box round theirs, its kinds theirs together, where the camera can be for any of them to be
// in reach, and its largest. A cell holding a copy that is taken is therefore always walked into.
#ifndef SFE_SCENE_FN
#define SFE_SCENE_FN
#endif

// The reach of anything drawn at any distance, and the bounds of a cell holding one: past any coordinate.
const float kSfeSceneAnywhere = 3.0e38f;

// A box's centre and half extent along one axis, from its least and most there: how every test below is given a box.
SFE_SCENE_FN float sfeSceneMid(float lo, float hi) {
    return (lo + hi) * 0.5f;
}
SFE_SCENE_FN float sfeSceneHalf(float lo, float hi) {
    return (hi - lo) * 0.5f;
}

// Whether a box (centre c, half extents e) lies wholly on the outer side of a view's plane (n the normal pointing in, w its
// distance: inside where n.p + w >= 0).
SFE_SCENE_FN bool sfeSceneOutsidePlane(float cx, float cy, float cz, float ex, float ey, float ez, float nx, float ny, float nz, float w) {
    return nx * cx + ny * cy + nz * cz + w < -(ex * abs(nx) + ey * abs(ny) + ez * abs(nz));
}

// Whether a sphere (centre c, radius r) lies wholly on the outer side of a view's plane, as sfeSceneOutsidePlane a box.
SFE_SCENE_FN bool sfeSceneSphereOutsidePlane(float cx, float cy, float cz, float r, float nx, float ny, float nz, float w) {
    return nx * cx + ny * cy + nz * cz + w < -r;
}

// Whether a box (centre c, half extents e) touches a sphere (centre s, radius r): a light's reach. A sphere of radius q
// touches it as a box of no extent does one of radius r + q.
SFE_SCENE_FN bool sfeSceneTouchesSphere(float cx, float cy, float cz, float ex, float ey, float ez, float sx, float sy, float sz, float r) {
    float dx = abs(cx - sx) - ex;
    float dy = abs(cy - sy) - ey;
    float dz = abs(cz - sz) - ez;
    dx = dx > 0.0f ? dx : 0.0f;
    dy = dy > 0.0f ? dy : 0.0f;
    dz = dz > 0.0f ? dz : 0.0f;
    return dx * dx + dy * dy + dz * dz <= r * r;
}

// Whether a copy whose origin stands at (ox, oz) across the ground is drawn from a camera at (fx, fz): no farther than its
// reach, or at any distance for a reach of 0.
SFE_SCENE_FN bool sfeSceneInReach(float ox, float oz, float reach, float fx, float fz) {
    if (reach <= 0.0f) {
        return true;
    }
    float ax = ox - fx;
    float az = oz - fz;
    return ax * ax + az * az <= reach * reach;
}

// Whether a camera at (fx, fz) stands where a cell's copies can be in reach: inside the square (least x, least z, most x,
// most z) round every one's reach.
SFE_SCENE_FN bool sfeSceneCellInReach(float lox, float loz, float hix, float hiz, float fx, float fz) {
    return fx >= lox && fx <= hix && fz >= loz && fz <= hiz;
}

// The radius of a box of half extents e: what its size is judged by.
SFE_SCENE_FN float sfeSceneRadius(float ex, float ey, float ez) {
    return sqrt(ex * ex + ey * ey + ez * ez);
}

// Whether something of `radius` is large enough for a view: in a shadow map (texelsPerMetre its texels a metre) one under
// minTexels texels changes nothing; any other view (texelsPerMetre 0) takes any size.
SFE_SCENE_FN bool sfeSceneLargeEnough(float radius, float texelsPerMetre, float minTexels) {
    return texelsPerMetre <= 0.0f || radius * texelsPerMetre >= minTexels;
}

// The distance from a point (px, py, pz) to a box (centre c, half extents e): 0 inside it.
SFE_SCENE_FN float sfeSceneBoxDistance(float cx, float cy, float cz, float ex, float ey, float ez, float px, float py, float pz) {
    float dx = max(abs(px - cx) - ex, 0.0f);
    float dy = max(abs(py - cy) - ey, 0.0f);
    float dz = max(abs(pz - cz) - ez, 0.0f);
    return sqrt(dx * dx + dy * dy + dz * dz);
}

// Whether something of `radius`, `nearest` from the eye at its nearest, spans at least `leastPixels` across on a camera's
// screen of `pixelsPerUnit` pixels a unit one unit away: one smaller is a speck, costing its whole mesh, or a cell's walk
// and its voxels, for a pixel or two. leastPixels 0: any size, as every view but the camera's takes; and the eye within it.
SFE_SCENE_FN bool sfeSceneSeenAcross(float radius, float nearest, float pixelsPerUnit, float leastPixels) {
    return leastPixels <= 0.0f || nearest <= 0.0f || 2.0f * radius * pixelsPerUnit >= leastPixels * nearest;
}

// Whether something drawn into the kinds `mask` (the scene's lists: the G-buffer, the shadows, ...) is wanted by a view that
// draws the kinds `viewMask`.
SFE_SCENE_FN bool sfeSceneWanted(uint mask, uint viewMask) {
    return (mask & viewMask) != 0u;
}

// The depth along a view's axis (fx, fy, fz, a unit vector) of a box's nearest point to the eye at (px, py, pz), the box's
// centre c and half extents e: what sfeClusterPixels (sfe_cluster_lod.glsl) takes as the depth a cell's or a copy's error
// shows at. Every point of the box lies at least this deep, so what is drawn of it is judged where it shows the largest.
SFE_SCENE_FN float sfeSceneNearestDepth(float cx, float cy, float cz, float ex, float ey, float ez, float px, float py, float pz,
                                        float fx, float fy, float fz) {
    return (cx - px) * fx + (cy - py) * fy + (cz - pz) * fz - (ex * abs(fx) + ey * abs(fy) + ez * abs(fz));
}

// Whether a cell's aggregate (SceneAggregates: everything under it as voxels of one size) is drawn in a view in place of
// everything under it, the walk stopping there: its error shows within `threshold` (`pixels`, sfeClusterPixels of the
// aggregate's error at the cell's nearest point), every copy under it is wanted by the view -- `everyKinds` the kinds all
// of them are drawn into, one of which the view draws --, and the largest of them shows no larger than `copyPixels`
// (`largestPixels`, sfeClusterPixels of its radius there): a cell's voxels cost the more the more of the screen they
// cover, where its copies, each its impostor or its own voxels, cost little; so a cell stands in only for copies too small
// to be worth drawing one by one. A cell holding another, with no less an error and no smaller a largest copy, never shows
// as less: of a walk down from the roots, the first cell that stands in is the coarsest, and nothing under it is drawn too.
SFE_SCENE_FN bool sfeSceneStandsIn(float pixels, float threshold, uint everyKinds, uint viewMask, float largestPixels, float copyPixels) {
    return pixels <= threshold && largestPixels <= copyPixels && (everyKinds & viewMask) != 0u;
}

#endif
