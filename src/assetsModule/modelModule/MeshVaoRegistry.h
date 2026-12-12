#pragma once
#include <array>
#include <mutex>
#include <unordered_map>

#include "Mesh.h"
#include "VertexStreams.h"
#include "assetsModule/RenderMeshData.h"
#include "containersModule/Singleton.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	// One entry per meshId, as the GPU culling reads it (std430 GpuMesh in shaders/gpu_cull.cs).
	struct GpuMesh {
		static constexpr size_t kMaxLodErrors = 6;
		uint32_t firstIndex = 0;
		uint32_t indexCount = 0;
		uint32_t firstVertex = 0;
		uint32_t vertexCount = 0;
		float boundsMin[3]{};
		uint32_t skinned = 0; // 0 rigid, 1 skinned, 2 + n skinned with pose bounds in slot n
		float boundsMax[3]{};
		uint32_t lodIndex = 0;  // 0 is the full detail mesh
		uint32_t lodCount = 1;  // levels in this mesh's chain, the same in every entry of it
		// Levels 1 on: how far each strays from the full mesh, a share of its extent (Mesh::lodErrors). The same in every
		// entry of the chain.
		float lodErrors[kMaxLodErrors]{};
		// And the widest piece of the full mesh each has none of left, the same share (Mesh::lodLost; 0 where it loses none).
		float lodLost[kMaxLodErrors]{};
		// The metres one unit of its first UV spans on it, at its own scale: what a texture laid by it asks for at a
		// distance (TextureStreaming); 0 where its UVs cover nothing. The same in every entry of the chain.
		float uvMetres = 0.f;
		// The root of its clusters' walk in the registry's pool (GpuClusterNode), kNoClusters for a mesh drawn whole.
		static constexpr uint32_t kNoClusters = UINT32_MAX;
		uint32_t clusterRoot = kNoClusters;
		// A skinned clustered mesh's: where its clusters' records of bones lie among the pool's skin words, less four words
		// for each cluster of the pool before its first -- a cluster's at clusterSkin + 4 * its id, counted round 2^32
		// (ClusterPoolPart::skins). 0 for any other mesh.
		uint32_t clusterSkin = 0;
	};

	struct ClusterMesh;

	// A cluster of the registry's pool, as the cluster pass reads it (sfe_clusters.glsl's SfeCluster, std430): its spheres in
	// its mesh's space, the errors of the group that made it and of the one that replaces it, each measured at its group's
	// sphere, and where its vertex list and its triangles start in the pool.
	struct GpuCluster {
		float bounds[4]{};
		float cone[4]{};      // xyz the axis, w the cutoff (above 1 culls nothing)
		float lodSelf[4]{};
		float lodParent[4]{};
		float selfError = 0.f;   // 0 for a cluster of the mesh as it is
		float parentError = 0.f; // ClusterMesh::kNever for a root
		uint32_t firstVertex = 0;
		uint32_t firstTriangle = 0;
		uint32_t triangleCount = 0;
		uint32_t mesh = 0;       // its mesh's id in the mesh table
		float selfLost = 0.f;    // what its own group has lost (ClusterGroup::lost), 0 for a cluster of the mesh as it is
		float parentLost = 0.f;  // and its parent, ClusterMesh::kNever for a root
	};
	static_assert(sizeof(GpuCluster) == 96);
	// A node of a mesh's walk in the pool (sfe_clusters.glsl's SfeClusterNode): its children's or its clusters' ids the pool's;
	// of a skinned mesh the lists of its bones and of its clusters' parents' (ClusterNode's bones and lodBones), as the
	// pool's skin words place them.
	struct GpuClusterNode {
		float bounds[4]{};
		float lodBounds[4]{};
		float parentError = 0.f;
		uint32_t first = 0;
		uint32_t count = 0;
		uint32_t leaf = 0;
		float parentLost = 0.f;
		uint32_t bones = 0;
		uint32_t lodBones = 0;
		uint32_t pad = 0;
	};
	static_assert(sizeof(GpuClusterNode) == 64);

	// One mesh's clusters as the pool keeps them, its ids made the pool's from the starts given: the records, the walk's
	// nodes (the root first), each cluster's vertex list (the mesh's own vertex ids) and its triangles (a word each, its
	// three corners a byte each from the lowest).
	//
	// A skinned mesh's clusters say which bones move them (ClusterMesh's "A skinned mesh"), in its skin words: a record
	// of four words for each cluster -- the list of its own bones, of its own group's, of its parent's, and 1 where its
	// own are one bone, which carries it whole --, then each list once, its count and its bones (ClusterMesh::kNoBone for
	// none); a list is where its count lies among the pool's skin words, 0 the empty one the pool starts with. Its vertex
	// lists each begin with the mesh's first vertex in the streams, the cluster's record giving the copy's bones where a
	// rigid one's gives that (sfe_vertex_input.glsl).
	struct ClusterPoolPart {
		std::vector<GpuCluster> clusters;
		std::vector<GpuClusterNode> nodes;
		std::vector<uint32_t> vertices;
		std::vector<uint32_t> triangles;
		std::vector<uint32_t> skins;
		// GpuMesh::clusterSkin, of a skinned mesh.
		uint32_t clusterSkin = 0;
		// The most nodes a tier of the walk holds: the cluster pass's walk takes up to kClusterTier a tier
		// (cluster_walk.cs's kFrontier), a mesh with a wider one drawn whole.
		uint32_t widestTier = 0;
	};
	constexpr uint32_t kClusterTier = 512;
	// `firstSkin` where its skin words start among the pool's, `vertexBase` the mesh's first vertex in the streams: both read
	// for a skinned mesh alone.
	ClusterPoolPart clusterPoolPart(const ClusterMesh& clusters, uint32_t meshId, uint32_t firstCluster, uint32_t firstNode,
		uint32_t firstVertex, uint32_t firstTriangle, uint32_t firstSkin = 0, uint32_t vertexBase = 0);

	// Every mesh shares one set of vertex buffers and one index buffer, so a draw differs from the next only in
	// its ranges -- which is what lets one indirect call cover many meshes. The vertices are kept in streams
	// (VertexStreams), a buffer each, at the same place in every one.
	class MeshVaoRegistry : public Singleton<MeshVaoRegistry> {
	public:
		const RenderMeshData& get(Mesh<Vertex3D>* mesh);
		const RenderMeshData& initMesh(Mesh<Vertex3D>* mesh);
		// All of a model's meshes in one trip to the main thread: from a loader thread, initMesh waits for the main
		// thread once per mesh, and a terrain of a thousand chunks waited a thousand times.
		void initMeshes(const std::vector<Mesh<Vertex3D>*>& meshes);
		// Room for `vertices` and `indices` more than are in use, made at once (any thread; done where the device is): many
		// models about to be put up one after another (ModelLoader::loadAll) grow the buffers once, not each time they
		// are full -- which copies up everything in them again.
		void reserve(size_t vertices, size_t indices);

		// The vertex streams bound at their bindings (VertexStreams::layout), for a draw of the registry's meshes. The
		// buffers are replaced when they grow: bound per frame, never cached.
		void bindVertexBuffers(Render::CommandListHandle cmd) const;
		Render::BufferHandle indexBuffer() const { return mIndexBuffer; }

		// Indexed by meshId; entry 0 is unused. Grows only, so its size doubles as a version.
		// Entries from `first` on. An entry never changes once added: offsets survive a grow.
		std::vector<GpuMesh> meshTable(size_t first = 0);
		// The entry of mesh `id` alone; an empty one (rigid, no levels) for an id it has none of.
		GpuMesh meshEntry(size_t id);
		size_t meshCount();

		// The pool of every clustered mesh's clusters (Mesh::clusters, made at load where Params Geometry/clusters asks;
		// ClusterPoolPart), each list a buffer, replaced as it grows: the records, the walks' nodes, the triangles and a
		// skinned mesh's bones the cluster pass reads (sfe_clusters.glsl), and the vertex lists a clustered group's vertex
		// shader reads its vertices by. A mesh with a tier of its walk wider than kClusterTier is drawn whole. Bound per
		// frame.
		struct ClusterBuffers {
			Render::BufferHandle clusters;
			Render::BufferHandle nodes;
			Render::BufferHandle vertices;
			Render::BufferHandle triangles;
			Render::BufferHandle skins;
		};
		ClusterBuffers clusterBuffers();
		// What a clustered group's vertex shader pulls its vertex from (sfe_vertex_input.glsl, SFE_CLUSTERED): the clusters'
		// vertex lists, and the place, surface and skin streams read as words -- at kPullBindings of set 0. addPullBindings
		// puts them in a layout, bindPull writes them into a set of it where they are not already (as a frame's buffers are
		// replaced, Limbs::bind).
		static constexpr std::array<uint32_t, 4> kPullBindings = { 80, 81, 82, 83 };
		static void addPullBindings(Render::DescriptorSetLayoutDesc& layout);
		void bindPull(Render::RenderHardwareInterface& rhi, Render::DescriptorSetHandle set);

	private:
		// `uploadNow` false for a caller that uploads a batch itself.
		void allocate(Mesh<Vertex3D>* mesh, RenderMeshData& data, bool uploadNow = true);
		void grow(size_t vertexCapacity, size_t indexCapacity);
		void upload(const Mesh<Vertex3D>* mesh, const RenderMeshData& data) const;
		// `count` vertices into the streams from vertex `first` on.
		void writeVertices(size_t first, const Vertex3D* vertices, size_t count) const;

		std::mutex mMutex;
		std::unordered_map<Mesh<Vertex3D>*, RenderMeshData> mMeshVAO;
		std::vector<GpuMesh> mMeshTable{ 1 };

		Render::BufferHandle mStreams[VertexStreams::kCount];
		Render::BufferHandle mIndexBuffer;
		size_t mVertexCapacity = 0;
		size_t mIndexCapacity = 0;
		uint32_t mVertexUsed = 0;
		uint32_t mIndexUsed = 0;
		uint32_t mNextMeshId = 1;

		// The mesh's clusters into the pool, its entry's clusterRoot and its data's clustered with them, where it has any.
		void addClusters(const Mesh<Vertex3D>& mesh, RenderMeshData& data, GpuMesh& entry);
		// The pool's lists: kept here as they are on the GPU, made again larger from these as one fills.
		enum ClusterList : size_t { kClusterRecords, kClusterNodes, kClusterVertices, kClusterTriangles, kClusterSkins, kClusterLists };
		std::vector<GpuCluster> mClusters;
		std::vector<GpuClusterNode> mClusterNodes;
		// The skin words start with the empty list (ClusterPoolPart).
		std::vector<uint32_t> mClusterSkins{ 0u };
		std::vector<uint32_t> mClusterVertices;
		std::vector<uint32_t> mClusterTriangles;
		Render::BufferHandle mClusterBuffers[kClusterLists];
		size_t mClusterCapacity[kClusterLists]{};
		// Each set's pull buffers as last written (bindPull).
		std::mutex mPullMutex;
		std::unordered_map<uint32_t, std::array<uint32_t, 4>> mPullBound;
	};
}
