#ifndef SFE_GPU_MESHES_GLSL
#define SFE_GPU_MESHES_GLSL
#include "sfe_shared.glsl"
// Every mesh's ranges in the shared buffers and its bounds: one entry per meshId, as the culls read it and the registry
// (MeshVaoRegistry.h, the C++ home of this text) writes it.

// The most levels coarser than the full mesh a chain has, and a mesh drawn whole, not by its clusters.
const uint kSfeMeshLodErrors = 6u;
const uint kSfeNoClusters = 0xFFFFFFFFu;

struct GpuMesh {
    uint firstIndex;
    uint indexCount;
    uint firstVertex;
    uint vertexCount;
    vec3 boundsMin;
    uint skinned; // 0 rigid, 1 skinned, 2 + n skinned with pose bounds in slot n
    vec3 boundsMax;
    uint lodIndex;              // 0 is the full detail mesh
    uint lodCount SFE_INIT(1u); // levels in this mesh's chain, the same in every entry of it
    // Levels 1 on: how much of how far each strays from the full mesh is noticed, a share of its extent (Mesh::lodErrors,
    // noticedError). The same in every
    // entry of the chain.
    float lodErrors[kSfeMeshLodErrors];
    // And the widest piece of the full mesh each has none of left, the same share (Mesh::lodLost; 0 where it loses none).
    float lodLost[kSfeMeshLodErrors];
    // The metres one unit of its first UV spans on it, at its own scale: what a texture laid by it asks for at a distance
    // (TextureStreaming); 0 where its UVs cover nothing. The same in every entry of the chain.
    float uvMetres;
    // The root of its clusters' walk in the registry's pool (sfe_clusters.glsl's SfeClusterNode), kSfeNoClusters for a
    // mesh drawn whole.
    uint clusterRoot SFE_INIT(kSfeNoClusters);
    // A skinned clustered mesh's: where its clusters' records of bones lie among the pool's skin words, less four words
    // for each cluster of the pool before its first -- a cluster's at clusterSkin + 4 * its id, counted round 2^32
    // (ClusterPoolPart::skins). 0 for any other mesh.
    uint clusterSkin;
    // The finest level of its chain held on the device (MeshStreaming): a copy is drawn at no finer level than this,
    // whole. The same in every entry of the chain; 0 for one held whole.
    uint lodHeld;
    // 1: its back side is never seen (Mesh::oneSided). The same in every entry of the chain.
    uint oneSided;
    uint pad[2];
};

#ifndef SFE_SHARED_TYPES
layout(SFE_SET(0, 26), std430) readonly buffer Meshes {
    GpuMesh meshes[];
};

// A skinned mesh's bounds without its pose: animation can move vertices past the bind pose, so they get this much of
// their largest half-extent added on every axis.
const float kSkinnedInflate = 0.5;
vec3 sfeSkinnedInflated(vec3 extents) {
    return extents + vec3(max(extents.x, max(extents.y, extents.z)) * kSkinnedInflate);
}
#endif
#endif
