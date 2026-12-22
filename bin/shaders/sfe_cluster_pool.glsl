#ifndef SFE_CLUSTER_POOL_GLSL
#define SFE_CLUSTER_POOL_GLSL
#include "sfe_shared.glsl"
// The registry's pool of clusters (MeshVaoRegistry, from ClusterMesh): a cluster's record and a node of its mesh's walk,
// as the cluster pass reads them (sfe_clusters.glsl).
// Shared with C++: assetsModule/modelModule/MeshVaoRegistry.h is its home (renderModule/GpuShared.h).

// A cluster of the registry's pool (MeshVaoRegistry, from ClusterMesh): its spheres in its mesh's space.
struct SfeCluster {
    vec4 bounds;        // round its triangles: for culling
    vec4 cone;          // its normals' cone: xyz the axis, w the cutoff (above 1 culls nothing)
    vec4 lodSelf;       // the sphere the group that made it is measured at
    vec4 lodParent;     // and the group that replaces it
    float selfError;    // 0 for a cluster of the mesh as it is
    float parentError;  // kSfeClusterNever for a root
    uint firstVertex;   // into the pool's vertex lists (sfeClusterVertices)
    uint firstTriangle; // into the pool's triangles
    uint triangleCount;
    uint mesh;          // its mesh's id in the mesh table
    float selfLost;     // what the group that made it has lost: 0 for a cluster of the mesh as it is
    float parentLost;   // and the group that replaces it: kSfeClusterNever for a root
};

// A node of a mesh's walk: its children, other nodes, or for a leaf a run of clusters; ids the pool's.
struct SfeClusterNode {
    vec4 bounds;        // holds every cluster's bounds below
    vec4 lodBounds;     // holds every one of their parents' spheres
    float parentError;  // the most of their parents' errors
    uint first;
    uint count;
    uint leaf;
    float parentLost;   // and of what their parents have lost
    uint bones;         // a skinned mesh's: the list of its clusters' bones
    uint lodBones;      // and of their parents' groups'
    uint pad;
};

#endif
