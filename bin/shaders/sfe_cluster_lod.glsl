#ifndef SFE_CLUSTER_LOD_GLSL
#define SFE_CLUSTER_LOD_GLSL
// Which clusters of a clustered mesh (assetsModule/modelModule/ClusterMesh.h) are drawn: one text for the GPU's walk of
// the clusters and for C++ (renderModule/ClusterLodRule.h), whose walk on the CPU (renderModule/ClusterSelect.h) is the
// one the GPU's is checked against, so the two cannot part. Written in what GLSL and C++ share, as sfe_lod.glsl: scalars,
// uint, bool, f-suffixed literals, no vectors and no includes; every function SFE_CLUSTER_FN, which C++ makes inline.
#ifndef SFE_CLUSTER_FN
#define SFE_CLUSTER_FN
#endif

// The error of what nothing replaces: a root cluster's replacement, which never passes.
const float kSfeClusterNever = 3.0e38f;

// The pixels an error of `error` (world units: the mesh's error times the instance's largest stretch) shows as at a
// sphere whose nearest point lies `depth` from the eye, in the same units: a cluster's by the distance to its centre less
// its radius (sfeClusterViewPixels), so its level does not change as the eye turns, as a mesh's does not (sfe_lod.glsl);
// a cell of the scene's tree by its box's nearest point along the view's axis (sfe_scene_walk.glsl). A perspective view's
// pixelsPerUnit is what a unit covers one unit away -- half the projection's [1][1] times the lines of the screen it is
// measured on -- and an error further off shows as that over its depth; an orthographic view's is what a unit covers at
// any depth. A sphere that reaches the near plane, or round the eye, shows as much as anything can: the finest of it is
// drawn. A sphere holding another, with no less an error, never shows as less, which is what keeps every cut of the graph
// whole (ClusterMesh).
SFE_CLUSTER_FN float sfeClusterPixels(float error, float depth, float pixelsPerUnit, uint perspective, float nearPlane) {
    if (error <= 0.0f) {
        return 0.0f;
    }
    if (error >= kSfeClusterNever) {
        return kSfeClusterNever;
    }
    if (perspective == 0u) {
        return error * pixelsPerUnit;
    }
    if (depth <= nearPlane) {
        return kSfeClusterNever;
    }
    return error * pixelsPerUnit / depth;
}

// What an error shows as in a view of the scene's, the rule a mesh's level is picked by (sfe_lod.glsl's sfeLodAllowed) for
// a cluster's sphere: by the player's camera's pixels at the sphere's nearest point (`depth` from that eye, its
// pixelsPerUnit and nearPlane), each step of `bias` halving them (a view seen blurred or small), and in a shadow map
// (texelsPerMetre above 0) never more than the map's texels show it as -- in a far cascade coarser than the camera asks,
// and under the camera, or behind it, still no finer than the map holds.
SFE_CLUSTER_FN float sfeClusterViewPixels(float error, float depth, float pixelsPerUnit, float nearPlane, uint bias, float texelsPerMetre) {
    float seen = sfeClusterPixels(error, depth, pixelsPerUnit, 1u, nearPlane);
    if (seen < kSfeClusterNever) {
        seen = seen / float(1u << bias);
    }
    if (texelsPerMetre > 0.0f) {
        float texels = sfeClusterPixels(error, 0.0f, texelsPerMetre, 0u, 0.0f);
        seen = texels < seen ? texels : seen;
    }
    return seen;
}

// A group passes in a view when its error shows within `threshold` pixels and what it has lost -- the widest stroke of
// the mesh it has none of left (ClusterGroup::lost) -- within `lostThreshold`: the two budgets a mesh's level is picked by
// (sfe_lod.glsl's sfeLodLevel), an edge moved and a twig gone. Each grows up the graph and its sphere holds those below,
// so a group that passes has every group under it pass.
SFE_CLUSTER_FN bool sfeClusterPasses(float pixels, float lostPixels, float threshold, float lostThreshold) {
    return pixels <= threshold && lostPixels <= lostThreshold;
}

// A cluster is drawn when the group it was made by passes and the group that replaces it does not: of every part of the
// mesh, the coarsest stand-in fine enough, once.
SFE_CLUSTER_FN bool sfeClusterDrawn(float selfPixels, float selfLostPixels, float parentPixels, float parentLostPixels,
    float threshold, float lostThreshold) {
    return sfeClusterPasses(selfPixels, selfLostPixels, threshold, lostThreshold)
        && !sfeClusterPasses(parentPixels, parentLostPixels, threshold, lostThreshold);
}

// A node of the walk holds a cluster to draw only while the most any of its clusters' replacements errs and has lost, at
// the sphere holding all of theirs, does not pass: when it does, every one of them is replaced by something coarser.
SFE_CLUSTER_FN bool sfeClusterNodeNeeded(float parentPixels, float parentLostPixels, float threshold, float lostThreshold) {
    return !sfeClusterPasses(parentPixels, parentLostPixels, threshold, lostThreshold);
}
#endif
