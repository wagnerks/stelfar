#pragma once
#include <array>
#include <atomic>
#include <mutex>
#include <unordered_map>

#include "Mesh.h"
#include "MeshStreamingPlan.h"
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
		// The finest level of its chain held on the device (MeshStreaming): a copy is drawn at no finer level than this,
		// whole. The same in every entry of the chain; 0 for one held whole.
		uint32_t lodHeld = 0;
		uint32_t pad[3]{};
	};
	static_assert(sizeof(GpuMesh) == 128);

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
	//
	// Each buffer is two regions. From its start what is put up for good -- a mesh whole, a streamed chain's coarsest
	// level --, one after another and never moved: models are never let go of. After it the streamed chains' pieces,
	// given out and taken back as free ranges (MeshStreaming::FreeRanges). Where a region has no room the buffers are laid
	// again (relayout): new ones, what is put up for good where it was, the pieces held packed after it, and the regions as
	// large as is asked -- the first as a reserve asks or a quarter more than it is to hold, the pieces' an eighth more than
	// the plan holds (streamPlan) or than they hold, whichever is more. The pieces' region is laid again smaller as soon as
	// it is half as large again as that, and a piece that finds no room waits for what was let go of to be given back
	// before the pieces are laid again. The bytes are moved on the device at the start of the next frame's list
	// (recordMoves): till then the frames draw from the old buffers -- the rest of a frame a mesh was put up in among its
	// waits, and the frames recorded before, for which the RHI keeps them -- by the table as it went up with them.
	//
	// A chain of levels of detail not drawn by its clusters is streamed (MeshStreaming.h, while Params Geometry/stream is
	// on as it is put up): laid in level order (MeshStreaming::levelOrder), its coarsest level where it was put up, for
	// good, and its finer ones, from the finest held on, as one piece of the start of its vertices and their indices, put
	// where there is room and let go of once no frame in flight reads it. Its table entries say where each level held lies,
	// and lodHeld the finest of them; its RenderMeshData where its coarsest lies. Every other mesh lies whole where it was
	// put up.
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
		// The vertices and indices a mesh takes as it is put up: all of them, or its coarsest level's where it is streamed.
		static std::pair<size_t, size_t> roomAtLoad(const Mesh<Vertex3D>& mesh);

		// The vertex streams bound at their bindings (VertexStreams::layout), for a draw of the registry's meshes. The
		// buffers are replaced as they are laid again: bound per frame, never cached.
		void bindVertexBuffers(Render::CommandListHandle cmd) const;
		Render::BufferHandle indexBuffer() const { return mBoundIndices; }
		// The buffers laid again since the last call (relayout) filled from the old ones on the device, into `cmd` before
		// anything in it reads them: at the start of every frame's list, on the device's thread.
		void recordMoves(Render::CommandListHandle cmd);

		// Indexed by meshId; entry 0 is unused. Grows only, so its size doubles as a version.
		// Entries from `first` on, `count` at most. A streamed chain's change as its levels do (takeChanged); offsets
		// survive a grow.
		std::vector<GpuMesh> meshTable(size_t first = 0, size_t count = SIZE_MAX);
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

		// The bytes a vertex takes in the streams, and an index.
		static constexpr uint64_t kVertexBytes = sizeof(VertexStreams::Place) + sizeof(VertexStreams::Surface) + sizeof(VertexStreams::Skin);
		static constexpr uint64_t kIndexBytes = sizeof(uint32_t);

		// Streaming (MeshStreaming.cpp drives it). What a measure of the copies gave (gpu_need.cs, scene_need.cs):
		// two words a mesh id -- the most pixels across a copy of its chain covers, all of them and those seen --, a chain's
		// at its full level's id. The device's thread.
		void streamNeed(const uint32_t* words, size_t count);
		// The streamed chains as the plan reads them (their full levels' ids in `ids`), `now` on its clock: those whose
		// levels held are all asked for at whole shares on `screen` told so (Chain::wanted). Any thread.
		std::vector<MeshStreaming::Chain> streamChains(double now, MeshStreaming::Screen screen, std::vector<uint32_t>& ids);
		// A plan's changes, each a chain's full level id and the finest level to hold it at, made from the next frame on in
		// place of the last plan's: the first `drops` to coarser levels, the rest to finer ones. What the pieces hold once
		// they are made is what their region is laid to. Any thread.
		void streamPlan(std::vector<std::pair<uint32_t, uint32_t>> changes, size_t drops);
		// The last plan's changes to finer levels not made yet. Any thread.
		size_t streamPending() const { return mFinerLeft.load(); }
		// Once a frame on the device's thread, before the table goes up: the pieces no frame in flight reads any more let go
		// of, and as many of the plan's changes made as `bytes` allows (one at least). The bytes sent.
		uint64_t streamFrame(uint64_t bytes, uint32_t framesInFlight);
		// The table's entries changed since the last call, as runs (first id, count): GpuScene sends them up again.
		std::vector<std::pair<uint32_t, uint32_t>> takeChanged();
		// The chain of `meshId` (its full level's) held at `level` or finer, as it is, while it is held (`add` 1, then -1):
		// what draws it by itself (MeshStreaming::Held).
		void hold(uint32_t meshId, uint32_t level, int add);
		// Whether it is held that fine, since a frame before this one (what was sent up with it is on the device): a mesh
		// that is not streamed always.
		bool holds(uint32_t meshId, uint32_t level);

		struct StreamStatus {
			uint64_t capacityBytes = 0; // the buffers'
			uint64_t fixedRoomBytes = 0; // of it the region of what is put up for good
			uint64_t pieceRoomBytes = 0; // and the pieces'
			uint64_t plannedBytes = 0;  // what the pieces hold once the last plan is made
			uint64_t fixedBytes = 0;    // what is never let go of: meshes whole, the streamed chains' coarsest levels
			uint64_t streamedBytes = 0; // the streamed chains' finer levels held
			uint64_t retiredBytes = 0;  // let go of, waiting for the frames in flight that read them
			uint64_t freeBytes = 0;
			uint64_t largestFreeBytes = 0; // the longest free range of vertices and of indices, in bytes together
			size_t freePieces = 0;
			size_t chains = 0;          // streamed
			std::array<size_t, MeshStreaming::kMostLevels> byHeld{}; // the streamed chains by the finest level held
			size_t changesLeft = 0;     // the last plan's changes not made yet
			size_t finerLeft = 0;       // of them, to finer levels
			uint64_t relaid = 0;        // times the buffers were laid again
		};
		StreamStatus streamStatus();

	private:
		// A streamed chain: where its coarsest level lies for good, and the piece its finer ones from `held` on lie in -- the
		// first prefix[held] vertices in level order, and the levels' indices, the coarsest of them first.
		struct Streamed {
			Mesh<Vertex3D>* mesh = nullptr;
			uint32_t meshId = 0; // its full level's
			uint32_t levels = 1;
			std::array<uint32_t, MeshStreaming::kMostLevels> prefix{};  // by level, the vertices it reaches in level order
			std::array<uint32_t, MeshStreaming::kMostLevels> indices{}; // by level, its indices
			uint32_t homeVertex = 0;
			uint32_t homeIndex = 0;
			uint32_t pieceVertex = 0;
			uint32_t pieceIndex = 0;
			uint32_t held = 0;
			uint64_t heldSince = 0; // the frame (streamFrame's) its levels were last changed on
			float need = 0.f;
			float seen = 0.f;
			double wanted = 0.0;
			std::array<uint32_t, MeshStreaming::kMostLevels> holds{}; // by level, how many hold it there

			uint32_t pinned() const;
			// The indices of its piece while it holds from `level` on.
			uint32_t pieceIndices(uint32_t level) const;
		};
		// A piece let go of on a frame, given back once the frames in flight then are done.
		struct Retired {
			uint64_t frame = 0;
			uint32_t vertex = 0;
			uint32_t vertices = 0;
			uint32_t index = 0;
			uint32_t indices = 0;
		};

		static bool streamed(const Mesh<Vertex3D>& mesh);
		// Where `vertices` and `indices` more of what is put up for good go, at its region's end: the buffers laid again with
		// that region larger where it has not that room -- as large as that asks, or a quarter more with `spare`. False past
		// 2^32 of either.
		bool takeFixed(size_t vertices, size_t indices, uint32_t& vertex, uint32_t& index, bool spare);
		// A range of `vertices` and one of `indices` among the pieces: where none is free that long and what was let go of
		// would make room once given back, none till then (false); else the buffers laid again, the pieces packed and their
		// region as large as pieceRoom asks. False where even that leaves none, nothing taken.
		bool takePiece(size_t vertices, size_t indices, uint32_t& vertex, uint32_t& index);
		// The pieces' region's vertices and indices: an eighth more than the plan's pieces hold, or than they hold with
		// `vertices` and `indices` more, whichever is more.
		std::pair<size_t, size_t> pieceRoom(size_t vertices, size_t indices) const;
		// New buffers, the regions as large as these: what is put up for good where it was, the pieces packed after it in
		// the order they lie, what was let go of left behind. The moves told to recordMoves.
		void relayout(size_t fixedVertices, size_t fixedIndices, size_t pieceVertices, size_t pieceIndices);
		// `mesh` put up at `vertex` and `index` (roomAtLoad's room): its data, its table entries, a streamed chain's record,
		// and what goes into the buffers appended to `vertices` and `indices`.
		void place(Mesh<Vertex3D>* mesh, RenderMeshData& data, uint32_t vertex, uint32_t index, std::vector<Vertex3D>& vertices,
			std::vector<uint32_t>& indices);
		// A chain's piece from `level` on, as it goes into the buffers.
		void pieceOf(const Streamed& chain, uint32_t level, std::vector<Vertex3D>& vertices, std::vector<uint32_t>& indices) const;
		// Its table entries as it holds its levels now, told to takeChanged.
		void writeEntries(const Streamed& chain);
		// Its finer levels from `level` on: a new piece sent up, or the old one's end let go of.
		bool refine(Streamed& chain, uint32_t level);
		void coarsen(Streamed& chain, uint32_t level);
		void retire(uint32_t vertex, uint32_t vertices, uint32_t index, uint32_t indices);
		// `count` vertices into the streams from vertex `first` on.
		void writeVertices(size_t first, const Vertex3D* vertices, size_t count) const;

		std::mutex mMutex;
		std::unordered_map<Mesh<Vertex3D>*, RenderMeshData> mMeshVAO;
		std::vector<GpuMesh> mMeshTable{ 1 };

		// What is written: the buffers as last laid.
		Render::BufferHandle mStreams[VertexStreams::kCount];
		Render::BufferHandle mIndexBuffer;
		// What the frames draw from: the same, but from a laying until its moves are recorded (recordMoves) the old ones.
		std::array<Render::BufferHandle, VertexStreams::kCount> mBoundStreams{};
		Render::BufferHandle mBoundIndices;
		// The regions (relayout): what is put up for good from the start, the pieces after it.
		size_t mFixedRoomVertices = 0;
		size_t mFixedRoomIndices = 0;
		size_t mPieceRoomVertices = 0;
		size_t mPieceRoomIndices = 0;
		// The pieces' free ranges.
		MeshStreaming::FreeRanges mFreeVertices;
		MeshStreaming::FreeRanges mFreeIndices;
		// What is put up for good (meshes whole, the streamed chains' coarsest levels: where the next goes), what the
		// streamed chains' pieces hold, and what they hold once the last plan is made.
		uint64_t mFixedVertices = 0;
		uint64_t mFixedIndices = 0;
		uint64_t mPieceVertices = 0;
		uint64_t mPieceIndices = 0;
		uint64_t mPlannedVertices = 0;
		uint64_t mPlannedIndices = 0;
		uint32_t mNextMeshId = 1;
		uint64_t mRelaid = 0;
		// The frame a piece first found no room on and waited for what was let go of (takePiece), 0 while none waits; and
		// the frames in flight, as streamFrame was last told.
		uint64_t mPieceWaitSince = 0;
		uint32_t mFramesInFlight = 2;
		// A relayout's bytes to move on the device (recordMoves): runs of units from the old buffers into the new ones, and
		// the old buffers let go of once the moves are recorded.
		using Run = MeshStreaming::Run;
		struct Move {
			std::array<Render::BufferHandle, VertexStreams::kCount> fromStreams{};
			std::array<Render::BufferHandle, VertexStreams::kCount> toStreams{};
			Render::BufferHandle fromIndices;
			Render::BufferHandle toIndices;
			std::vector<Run> vertices;
			std::vector<Run> indices;
		};
		std::vector<Move> mMoves;
		std::vector<Render::BufferHandle> mMovedFrom;
		// The buffers the last frame's list copied from, let go of at the next (a backend may look them up as it sends the
		// list); the RHI keeps them until the frames that read them are done.
		std::vector<Render::BufferHandle> mCopiedFrom;

		std::vector<Streamed> mStreamed;
		std::unordered_map<uint32_t, uint32_t> mStreamedOf; // a chain's full level id -> its place in mStreamed
		std::vector<Retired> mRetired;
		// The last plan's changes, the next to make.
		std::vector<std::pair<uint32_t, uint32_t>> mChanges;
		size_t mChangeNext = 0;
		size_t mChangeDrops = 0;
		std::atomic<size_t> mFinerLeft{ 0 };
		std::vector<std::pair<uint32_t, uint32_t>> mChanged;
		uint64_t mFrame = 0;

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
