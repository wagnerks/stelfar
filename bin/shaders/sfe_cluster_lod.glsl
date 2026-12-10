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
// sphere whose nearest point lies `depth` along the view's axis (the sphere's centre's depth less its radius, the same
// units). A perspective view's pixelsPerUnit is what a unit covers one unit deep -- half the projection's [1][1] times
// the lines of the screen it is measured on -- and an error further off shows as that over its depth; an orthographic
// view's (a shadow cascade's) is what a unit covers at any depth. A sphere that reaches the near plane, or behind the
// eye, shows as much as anything can: the finest of it is drawn. A sphere holding another, with no less an error, never
// shows as less, which is what keeps every cut of the graph whole (ClusterMesh).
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

// A cluster is drawn when the group it was made by shows its error within `threshold` pixels and the group that replaces
// it does not: of every part of the mesh, the coarsest stand-in fine enough, once.
SFE_CLUSTER_FN bool sfeClusterDrawn(float selfPixels, float parentPixels, float threshold) {
    return selfPixels <= threshold && parentPixels > threshold;
}

// A node of the walk holds a cluster to draw only while the most any of its clusters' replacements shows as is over the
// threshold: within it, every one of them is replaced by something coarser.
SFE_CLUSTER_FN bool sfeClusterNodeNeeded(float parentPixels, float threshold) {
    return parentPixels > threshold;
}
#endif
