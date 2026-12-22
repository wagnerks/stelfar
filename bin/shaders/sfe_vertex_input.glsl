#ifndef SFE_VERTEX_INPUT_GLSL
#define SFE_VERTEX_INPUT_GLSL
// A vertex of the registry's meshes as a vertex shader of the scene's lists reads it: aPos, aNormal, aTexCoords, aTangents,
// aBiTangents, aBoneIds, aWeights, aTexCoords1 and aLimb (VertexStreams::layout's locations), filled by SFE_FETCH_VERTEX(),
// the first thing its main does. Include after sfe.glsl and sfe_scene.glsl.
//
// A group drawn by its meshes' clusters (GpuScene::DrawGroup::clustered, SFE_CLUSTERED) has no vertex input: its draw's
// indices are those the cluster pass laid out (cluster_expand.cs), each the slot of a visible cluster's record among the
// view's instances shifted up by eight, over the corner of the cluster's own vertex list it is (kSfeClusterCorners). The
// record (SceneClusters) holds the copy's entity and material as an instance's does, then where the cluster's vertex list
// starts in the pool and where its mesh's vertices start in the streams: the vertex is read from the streams as stored
// (VertexStreams::Place, 8 words; Surface, 6), each part as the vertex input would have turned it. Its instance is that
// record (SFE_INSTANCE_ID), and its vertex in its mesh (SFE_MESH_VERTEX_ID) the list's entry, so whatever the shader does
// with them reads as for the mesh drawn whole. A skinned mesh's (the variant without SFE_RIGID) holds the copy's bones in
// the record's third word, where a rigid one's list starts, as an instance's does; its list starts at the fourth, and
// begins with where its mesh's vertices start (MeshVaoRegistry's ClusterPoolPart); and the bones its vertex hangs from
// are read from the skin stream (VertexStreams::Skin, 4 words).
#ifdef SFE_CLUSTERED
// The corners a cluster's vertex list may have: the low bits of an index (ClusterMeshOptions::maxVertices's most).
const uint kSfeClusterCorners = 256u;

// Each cluster's vertices, the mesh's own vertex ids (MeshVaoRegistry's cluster pool).
layout(SFE_SET(0, 80), std430) readonly buffer SfeClusterVertices {
    uint sfeClusterVertices[];
};
// The registry's vertex streams, read as words.
layout(SFE_SET(0, 81), std430) readonly buffer SfeVertexPlaces {
    uint sfeVertexPlaces[];
};
layout(SFE_SET(0, 82), std430) readonly buffer SfeVertexSurfaces {
    uint sfeVertexSurfaces[];
};
#ifndef SFE_RIGID
layout(SFE_SET(0, 83), std430) readonly buffer SfeVertexSkins {
    uint sfeVertexSkins[];
};
#endif

vec3 aPos;
vec3 aNormal;
vec2 aTexCoords;
vec3 aTangents;
vec3 aBiTangents;
ivec4 aBoneIds;
vec4 aWeights;
vec2 aTexCoords1;
uint aLimb;
uint sfeClusterMeshVertex;

#undef SFE_INSTANCE_ID
#define SFE_INSTANCE_ID (uint(SFE_VERTEX_ID) / kSfeClusterCorners)
#undef SFE_MESH_VERTEX_ID
#define SFE_MESH_VERTEX_ID sfeClusterMeshVertex

// Three snorm16 parts from two words, as a Short4Norm attribute reads them.
vec3 sfeVertexSnorm3(uint xy, uint zw) {
    return vec3(unpackSnorm2x16(xy), unpackSnorm2x16(zw).x);
}

void sfeFetchVertex() {
    uint index = uint(SFE_VERTEX_ID);
    SfeInstance record = sfeInstances[index / kSfeClusterCorners];
#ifdef SFE_RIGID
    sfeClusterMeshVertex = sfeClusterVertices[record.boneOffset + index % kSfeClusterCorners];
    uint v = record.cluster + sfeClusterMeshVertex;
#else
    sfeClusterMeshVertex = sfeClusterVertices[record.cluster + 1u + index % kSfeClusterCorners];
    uint v = sfeClusterVertices[record.cluster] + sfeClusterMeshVertex;
#endif
    uint p = v * 8u;
    aPos = uintBitsToFloat(uvec3(sfeVertexPlaces[p], sfeVertexPlaces[p + 1u], sfeVertexPlaces[p + 2u]));
    aTexCoords = uintBitsToFloat(uvec2(sfeVertexPlaces[p + 3u], sfeVertexPlaces[p + 4u]));
    aTexCoords1 = uintBitsToFloat(uvec2(sfeVertexPlaces[p + 5u], sfeVertexPlaces[p + 6u]));
    aLimb = sfeVertexPlaces[p + 7u];
    uint s = v * 6u;
    aNormal = sfeVertexSnorm3(sfeVertexSurfaces[s], sfeVertexSurfaces[s + 1u]);
    aTangents = sfeVertexSnorm3(sfeVertexSurfaces[s + 2u], sfeVertexSurfaces[s + 3u]);
    aBiTangents = sfeVertexSnorm3(sfeVertexSurfaces[s + 4u], sfeVertexSurfaces[s + 5u]);
#ifdef SFE_RIGID
    aBoneIds = ivec4(-1);
    aWeights = vec4(0.0);
#else
    // Four signed 16-bit bones, then four weights in 65535ths, as a Short4 and a UShort4Norm attribute read them.
    uint k = v * 4u;
    uint b01 = sfeVertexSkins[k];
    uint b23 = sfeVertexSkins[k + 1u];
    aBoneIds = ivec4(int(b01 << 16u) >> 16, int(b01) >> 16, int(b23 << 16u) >> 16, int(b23) >> 16);
    aWeights = vec4(unpackUnorm2x16(sfeVertexSkins[k + 2u]), unpackUnorm2x16(sfeVertexSkins[k + 3u]));
#endif
}
#define SFE_FETCH_VERTEX() sfeFetchVertex()
#else
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec3 aNormal;
layout(location = 2) in vec2 aTexCoords;
layout(location = 3) in vec3 aTangents;
layout(location = 4) in vec3 aBiTangents;
layout(location = 5) in ivec4 aBoneIds;
layout(location = 6) in vec4 aWeights;
layout(location = 7) in vec2 aTexCoords1;
// The limb a plant's vertex hangs on, where its model names its limbs, 0 for none (sfeOnLimb, Limbs::attach,
// VertexStreams::Place::limb).
layout(location = 8) in uint aLimb;
#define SFE_FETCH_VERTEX()
#endif
#endif
