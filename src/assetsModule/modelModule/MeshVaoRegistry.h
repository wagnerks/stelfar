#pragma once
#include <array>
#include <atomic>
#include <memory>
#include <mutex>
#include <unordered_map>

#include "Mesh.h"
#include "MeshLevelWork.h"
#include "MeshPool.h"
#include "MeshStreamingPlan.h"
#include "VertexStreams.h"
#include "assetsModule/RenderMeshData.h"
#include "containersModule/Singleton.h"
#include "renderModule/DeviceLife.h"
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

	// Every mesh put up: its id, its entries in the table the culls read (GpuMesh, one a level, consecutive), and where it
	// lies in the buffers all meshes share (MeshPool) -- what is held whole for good, and each streamed chain's piece.
	//
	// A chain of levels of detail not drawn by its clusters is streamed (MeshStreaming.h, while Params Geometry/stream is
	// on as it is put up): laid in level order (MeshStreaming::levelOrder), it holds one piece -- the first prefix[held]
	// vertices, and the indices of each level from its coarsest down to `held`, the coarsest first. Put up with its
	// coarsest level; made finer by the rest of what the finer level takes, made ready by a worker from the mesh the CPU
	// keeps (MeshLevelWork) and written where the piece grows (MeshPool::grow) -- at its end where that is free, else in a
	// new range the piece is moved to, by a copy on the device, as the change is made. A change is made, its entries and
	// lodHeld told, on the first frame after the worker wrote it, so what it wrote is on the device before anything reads
	// it. Made coarser, its end is let go of; a chain none asks for lets go of its piece whole (lodHeld its levels: none of
	// it drawn). Its table entries say where each level held lies; its RenderMeshData where its coarsest was put up.
	//
	// The table is the registry's on the device too (sendTable): what changed sent up once a frame, the frame's buffers
	// taken with it. The pool laid again moves every piece: the worker that lays it makes the table anew with it, on the
	// device as well, and the device's thread puts both in place at once.
	class MeshVaoRegistry : public Singleton<MeshVaoRegistry>, private MeshPool::Owner {
	public:
		const RenderMeshData& get(Mesh<Vertex3D>* mesh);
		const RenderMeshData& initMesh(Mesh<Vertex3D>* mesh);
		// All of a model's meshes in one trip to the main thread: from a loader thread, initMesh waits for the main
		// thread once per mesh, and a terrain of a thousand chunks waited a thousand times.
		void initMeshes(const std::vector<Mesh<Vertex3D>*>& meshes);
		// Room for `vertices` and `indices` more than are in use, made at once (any thread; done where the device is): many
		// models about to be put up one after another (ModelLoader::loadAll) make the buffers larger once, not each time they
		// are full.
		void reserve(size_t vertices, size_t indices);
		// The vertices and indices a mesh takes as it is put up: all of them, or its coarsest level's where it is streamed.
		static std::pair<size_t, size_t> roomAtLoad(const Mesh<Vertex3D>& mesh);

		// The vertex streams bound at their bindings (VertexStreams::layout), for a draw of the registry's meshes. The
		// buffers are replaced as they are made larger or laid again: bound per frame, never cached. The frame's: those the
		// table sent up with it points into (sendTable).
		void bindVertexBuffers(Render::CommandListHandle cmd) const;
		Render::BufferHandle indexBuffer() const { return mPool.boundIndices(); }
		const std::array<Render::BufferHandle, VertexStreams::kCount>& vertexBuffers() const { return mPool.boundStreams(); }
		// What is moved on the device up to the frame's table (sendTable; this call where none was sent) -- the buffers made
		// anew filled from the old ones, the pieces moved --, into `cmd` before anything in it reads them: at the start of
		// every frame's list, on the device's thread. What is asked after it (a model put up while the device's thread
		// waits) is the next frame's, with its entries.
		void recordMoves(Render::CommandListHandle cmd);

		// Indexed by meshId; entry 0 is unused. Grows only, so its size doubles as a version.
		// Entries from `first` on, `count` at most, as they are now.
		std::vector<GpuMesh> meshTable(size_t first = 0, size_t count = SIZE_MAX);
		// The entry of mesh `id` alone; an empty one (rigid, no levels) for an id it has none of.
		GpuMesh meshEntry(size_t id);
		// The same as the frame's table has it (sendTable), for a draw recorded in the frame: where it lies in the frame's
		// buffers, whatever was moved since. Empty for a mesh put up after it.
		GpuMesh drawnEntry(size_t id);
		size_t meshCount();
		// The frame's table on the device, once a frame on the device's thread before anything reads it: what changed since
		// the last call sent up, the buffer made again larger, whole, where it is full. The buffers drawn from in the frame
		// are those it points into (vertexBuffers), filled by the moves asked till now (recordMoves). Replaced as it grows or
		// the buffers are laid again: bound per frame.
		Render::BufferHandle sendTable();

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
		static constexpr uint64_t kVertexBytes = MeshPool::kVertexBytes;
		static constexpr uint64_t kIndexBytes = MeshPool::kIndexBytes;

		// Streaming (MeshStreaming.cpp drives it). What a measure of the copies gave (gpu_need.cs, scene_need.cs):
		// two words a mesh id -- the most pixels across a copy of its chain covers, all of them and those seen --, a chain's
		// at its full level's id. The device's thread.
		void streamNeed(const uint32_t* words, size_t count);
		// The streamed chains as the plan reads them (their full levels' ids in `ids`), `now` on its clock: those whose
		// levels held are all asked for at whole shares on `screen` told so (Chain::wanted), and those asked for at all
		// (Chain::asked). A chain with a change on its way is told as it will be. Any thread.
		std::vector<MeshStreaming::Chain> streamChains(double now, MeshStreaming::Screen screen, std::vector<uint32_t>& ids);
		// A plan's changes, each a chain's full level id and the finest level to hold it at (its levels: none), made from the
		// next frame on in place of the last plan's: the first `drops` to coarser levels, the rest to finer ones. What the
		// meshes hold once they are made is what the buffers are made as large as, the two together within `budget` bytes
		// where that holds it with an eighth to spare. Any thread.
		void streamPlan(std::vector<std::pair<uint32_t, uint32_t>> changes, size_t drops, uint64_t budget = UINT64_MAX);
		// The last plan's changes to finer levels not made yet, those on their way among them. Any thread.
		size_t streamPending() const { return mFinerLeft.load(); }
		// Once a frame on the device's thread, before the table goes up: what no frame in flight reads any more given back,
		// the buffers a worker made anew put in place, the changes the workers made ready made, and the plan's next changes
		// begun -- the coarser at once, the finer as long as what is on its way to the device stays within `bytes` (one at
		// least), `most` chains changed or tried at the most --; one stretch cleared for those short of room. While the pool
		// is laid again none is made or begun. The bytes begun.
		uint64_t streamFrame(uint64_t bytes, uint32_t framesInFlight, size_t most = SIZE_MAX);
		// Every change on its way made ready, and the buffers made anew, those no worker took yet by the caller: the next
		// streamFrame makes them all. Any thread.
		void streamWait();
		// Everything it has on the device let go of (Render::DeviceLife), each mesh's place and id kept; makeOnDevice makes
		// the buffers again as long and writes each mesh where it lay, a streamed one with the levels it held, from the
		// meshes the CPU keeps. Main thread, the device idle.
		void letGoOfDevice();
		void makeOnDevice();
		// Joins the device's life (Render::DeviceLife), the assets' layer.
		void init() override;
		// The chain of `meshId` (its full level's) held at `level` or finer, as it is, while it is held (`add` 1, then -1):
		// what draws it by itself (MeshStreaming::Held).
		void hold(uint32_t meshId, uint32_t level, int add);
		// Whether it is held that fine, since a frame before this one (what was sent up with it is on the device): a mesh
		// that is not streamed always.
		bool holds(uint32_t meshId, uint32_t level);

		struct StreamStatus {
			uint64_t capacityBytes = 0;  // the buffers'
			uint64_t plannedBytes = 0;   // what the meshes hold once the last plan is made
			uint64_t wholeBytes = 0;     // the meshes held whole, for good
			uint64_t rootBytes = 0;      // the streamed chains' coarsest levels held
			uint64_t streamedBytes = 0;  // and their finer levels, those on their way among them
			uint64_t retiredBytes = 0;   // let go of, or moved from, waiting for the frames in flight that read them
			uint64_t freeBytes = 0;
			uint64_t largestFreeBytes = 0; // the longest free range of vertices and of indices, in bytes together
			size_t freePieces = 0;
			size_t chains = 0;           // streamed
			size_t bare = 0;             // of them holding none
			std::array<size_t, MeshStreaming::kMostLevels> byHeld{}; // the others by the finest level held
			size_t changesLeft = 0;      // the last plan's changes not made yet
			size_t finerLeft = 0;        // of them, to finer levels
			size_t onTheirWay = 0;       // changes a worker makes ready
			bool remaking = false;       // the buffers made anew by a worker, or laid again
			uint64_t sentBytes = 0;      // all written to the device: the meshes put up, and the levels made ready
			uint64_t movedBytes = 0;     // all moved on the device: pieces moved, buffers made larger or laid again
			uint64_t resized = 0;        // times the buffers were made anew
			uint64_t clearings = 0;      // stretches made free by moving the pieces in them
		};
		StreamStatus streamStatus();

	private:
		// A streamed chain: its levels in level order, and its piece in the pool, which holds them -- the first prefix[held]
		// vertices, and the levels' indices from the coarsest down to `held`, the coarsest first.
		struct Streamed {
			Mesh<Vertex3D>* mesh = nullptr;
			uint32_t meshId = 0; // its full level's
			uint32_t levels = 1;
			uint32_t piece = 0;
			std::array<uint32_t, MeshStreaming::kMostLevels> prefix{};  // by level, the vertices it reaches in level order
			std::array<uint32_t, MeshStreaming::kMostLevels> indices{}; // by level, its indices
			uint32_t held = 0;      // `levels` where it holds none
			uint32_t going = 0;     // while a change is on its way (busy), the level it makes
			bool busy = false;
			uint64_t heldSince = 0; // the frame (the pool's) its levels were last changed on
			float need = 0.f;
			float seen = 0.f;
			double wanted = -1.0;   // on the plan's clock; below 0 till the first plan has seen it
			double asked = -1.0;
			std::array<uint32_t, MeshStreaming::kMostLevels> holds{}; // by level, how many hold it there

			uint32_t pinned() const;
			// The indices of its piece while it holds from `level` on: its levels' from the coarsest down to it (none past its
			// levels); those coarser than `level` lie before that level's.
			uint32_t pieceIndices(uint32_t level) const;
			// Its piece's vertices while it holds from `level` on.
			uint32_t pieceVertices(uint32_t level) const { return level < levels ? prefix[level] : 0u; }
			MeshPool::Units units(const uint32_t level) const { return { pieceVertices(level), pieceIndices(level) }; }
		};

		static bool streamed(const Mesh<Vertex3D>& mesh);
		// `mesh` put up at `at` (roomAtLoad's room): its data, its table entries, a streamed chain's record and piece, and
		// what goes into the buffers appended to `vertices` and `indices`.
		void place(Mesh<Vertex3D>* mesh, RenderMeshData& data, MeshPool::Place at, std::vector<Vertex3D>& vertices, std::vector<uint32_t>& indices);
		// A chain's entries, its levels', as it holds them with its piece at `at`.
		static void entriesOf(const Streamed& chain, MeshPool::Place at, GpuMesh* entries);
		// Its table entries as it holds its levels now, sent up with the next table.
		void writeEntries(const Streamed& chain);
		// Made finer: room found, the change on its way. False where it waits for room.
		bool refine(Streamed& chain, uint32_t level);
		// The changes made ready made: each chain's piece where its growth put it.
		void makeReadyChanges();
		void coarsen(Streamed& chain, uint32_t level);
		// The frame's table and buffers taken (sendTable): the moves asked till now are its, the buffers they fill drawn
		// from in it, and its entries kept as they are while they change after (drawnEntry).
		void seal();
		// The pool laid again: the table made anew by the worker that lays it, every streamed chain's entries where its
		// piece lies then, and the device's copy made from it; put in place with it. What the worker reads does not change
		// while the pool is laid again (no change is made, nothing is put up): read with no lock.
		void prepare(const MeshPool::Remake& remake) override;
		void put(const MeshPool::Remake& remake) override;

		std::mutex mMutex;
		std::unordered_map<Mesh<Vertex3D>*, RenderMeshData> mMeshVAO;
		MeshPool mPool{ this };
		MeshLevelWork mWork{ mPool };
		std::vector<GpuMesh> mMeshTable{ 1 };
		uint32_t mNextMeshId = 1;
		// The table on the device: its length, the entries sent up, the runs changed since, and the buffers it was in, let go
		// of at the next frame (the frames recorded before read them, the RHI keeps them till those are done).
		Render::BufferHandle mTable;
		size_t mTableCapacity = 0;
		size_t mTableSent = 0;
		std::vector<std::pair<uint32_t, uint32_t>> mChanged;
		std::vector<Render::BufferHandle> mTablesLeft;
		// Since the frame's table was taken: its length then, its entries changed since as they were (in the order they were
		// kept, sorted by id once one is looked up: thousands may change in a frame), and the table as it was where the pool
		// was laid again since (mDrawn).
		size_t mSealedCount = 0;
		std::vector<std::pair<uint32_t, GpuMesh>> mDrawnBefore;
		bool mDrawnSorted = true;
		std::vector<GpuMesh> mDrawnTable;
		bool mDrawn = false;
		// Made by the worker that lays the pool again, put in place with it.
		std::vector<GpuMesh> mLaidTable;
		Render::BufferHandle mLaidTableBuffer;
		size_t mLaidTableCapacity = 0;

		std::vector<Streamed> mStreamed;
		std::unordered_map<uint32_t, uint32_t> mStreamedOf; // a chain's full level id -> its place in mStreamed
		std::vector<uint32_t> mChainOf;                     // a piece's id -> its chain's place in mStreamed
		// The last plan's changes not made yet, in the order to make them: a chain's full level id and the level.
		std::vector<std::pair<uint32_t, uint32_t>> mChanges;
		std::atomic<size_t> mFinerLeft{ 0 };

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
		Render::DeviceLife::Membership mDeviceLife;
	};
}
