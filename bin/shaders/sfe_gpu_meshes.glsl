#ifndef SFE_GPU_MESHES_GLSL
#define SFE_GPU_MESHES_GLSL
// Every mesh's ranges in the shared buffers and its bounds, as GpuScene uploads them: mirrors SFE::GpuMesh
// (MeshVaoRegistry.h) field for field.
struct GpuMesh {
    uint firstIndex;
    uint indexCount;
    uint firstVertex;
    uint vertexCount;
    vec3 boundsMin;
    uint skinned;
    vec3 boundsMax;
    uint lodIndex;
    uint lodCount;
    float lodErrors[6]; // levels 1 on, a share of the mesh's extent
    float lodLost[6];   // and the widest piece each has none of left, the same share
    float uvMetres;     // the metres a unit of its first UV spans on it (TextureStreaming); 0 where its UVs cover nothing
    uint clusterRoot;   // the root of its clusters' walk in the registry's pool (sfe_clusters.glsl), 0xFFFFFFFF for none
    uint clusterSkin;   // a skinned one's: its clusters' records of bones at clusterSkin + 4 * the cluster's id (sfe_clusters.glsl)
    uint lodHeld;       // the finest level of its chain on the device (MeshStreaming): none finer is drawn; the same in every entry
    uint _heldPad0;
    uint _heldPad1;
    uint _heldPad2;
};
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
