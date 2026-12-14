#pragma once
#include <array>
#include <atomic>
#include <memory>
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
	// Each buffer is given out as ranges (MeshStreaming::FreeRanges): a mesh held whole for good, nearest the start where it
	// fits, never moved; and each streamed chain's piece, the best fit, moved where room is wanted. Where no free range is as
	// long as is asked, though the free ones together are, the pieces of the stretch that holds the least are moved out of it
	// (MeshStreaming::clearing), and once no frame in flight reads it the stretch is free whole; where the free ones together
	// are not, the buffer is made larger, an eighth more than what the plan holds (streamPlan) or than it holds with the ask,
	// within what the plan's budget leaves of the other -- at that bound a level waits for what was let go of and what is on
	// its way, and the buffer is made larger past it only once none is and it still does not fit. It is made smaller once it
	// is half as large again as that, or both are past the budget where that fits inside it, laid again. A buffer made
	// larger or smaller keeps everything where it was: new ones, the old copied into them on the device at the start of the
	// next frame's list (recordMoves). Till then the frames draw from the old ones -- the rest of a frame a mesh was put up
	// in among its waits, and the frames recorded before, for which the RHI keeps them -- by the table as it went up with
	// them.
	//
	// A chain of levels of detail not drawn by its clusters is streamed (MeshStreaming.h, while Params Geometry/stream is
	// on as it is put up): laid in level order (MeshStreaming::levelOrder), it holds one piece -- the first prefix[held]
	// vertices, and the indices of each level from its coarsest down to `held`, the coarsest first. Put up with its
	// coarsest level; made finer by the rest of what the finer level takes, made ready by a worker from the mesh the CPU
	// keeps (the vertices put in level order and in the streams, the indices read in it) and written where the piece grows --
	// at its end where that is free, else in a new range the piece is moved to, by a copy on the device, as the change is
	// made. A change is made, its entries and lodHeld told, on the first frame after the worker wrote it, so what it wrote is
	// on the device before anything reads it. Made coarser, its end is let go of; a chain none asks for lets go of its piece
	// whole (lodHeld its levels: none of it drawn). What is let go of is given back once no frame in flight reads it. Its
	// table entries say where each level held lies; its RenderMeshData where its coarsest was put up.
	class MeshVaoRegistry : public Singleton<MeshVaoRegistry> {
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
		// buffers are replaced as they are made larger or smaller: bound per frame, never cached. The frame's: those the
		// table sent up with it points into (takeChanged).
		void bindVertexBuffers(Render::CommandListHandle cmd) const;
		Render::BufferHandle indexBuffer() const { return mBoundIndices; }
		const std::array<Render::BufferHandle, VertexStreams::kCount>& vertexBuffers() const { return mBoundStreams; }
		// What is moved on the device up to the frame's table (takeChanged; this call where none was taken) -- the buffers
		// laid again filled from the old ones, the pieces moved --, into `cmd` before anything in it reads them: at the
		// start of every frame's list, on the device's thread. What is asked after it (a model put up while the device's
		// thread waits) is the next frame's, with its entries.
		void recordMoves(Render::CommandListHandle cmd);

		// Indexed by meshId; entry 0 is unused. Grows only, so its size doubles as a version.
		// Entries from `first` on, `count` at most. A streamed chain's change as its levels do (takeChanged); offsets
		// survive a grow.
		std::vector<GpuMesh> meshTable(size_t first = 0, size_t count = SIZE_MAX);
		// The entry of mesh `id` alone; an empty one (rigid, no levels) for an id it has none of.
		GpuMesh meshEntry(size_t id);
		// The same as the frame's table has it (takeChanged), for a draw recorded in the frame: where it lies in the frame's
		// buffers, whatever was moved since. Empty for a mesh put up after it.
		GpuMesh drawnEntry(size_t id);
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
		// the changes the workers made ready made, the buffers made as large as the plan holds, and the plan's next changes
		// begun -- the coarser at once, the finer as long as what is on its way to the device stays within `bytes` (one at
		// least); one stretch cleared for those short of room. The bytes begun.
		uint64_t streamFrame(uint64_t bytes, uint32_t framesInFlight);
		// Every change on its way made ready, those no worker took yet by the caller: the next streamFrame makes them all.
		// Any thread.
		void streamWait();
		// The table's entries changed since the last call, as runs (first id, count): GpuScene sends them up again. The
		// frame's table: the buffers drawn from in the frame are those it points into (vertexBuffers), filled by the moves
		// asked till now (recordMoves).
		std::vector<std::pair<uint32_t, uint32_t>> takeChanged();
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
			uint64_t sentBytes = 0;      // all written to the device: the meshes put up, and the levels made ready
			uint64_t movedBytes = 0;     // all moved on the device: pieces moved, buffers made larger or smaller
			uint64_t resized = 0;        // times a buffer was made larger or smaller
			uint64_t clearings = 0;      // stretches made free by moving the pieces in them
		};
		StreamStatus streamStatus();

	private:
		// A streamed chain: its levels in level order, and the piece it holds them in -- the first prefix[held] vertices, and
		// the levels' indices from the coarsest down to `held`, the coarsest first.
		struct Streamed {
			Mesh<Vertex3D>* mesh = nullptr;
			uint32_t meshId = 0; // its full level's
			uint32_t levels = 1;
			std::array<uint32_t, MeshStreaming::kMostLevels> prefix{};  // by level, the vertices it reaches in level order
			std::array<uint32_t, MeshStreaming::kMostLevels> indices{}; // by level, its indices
			uint32_t pieceVertex = 0;
			uint32_t pieceIndex = 0;
			uint32_t held = 0;      // `levels` where it holds none
			uint32_t going = 0;     // while a change is on its way (busy), the level it makes
			bool busy = false;
			uint64_t heldSince = 0; // the frame (streamFrame's) its levels were last changed on
			uint64_t movedOn = 0;   // the frame its piece last came to where it is, by a change made or a move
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
		};
		// A stretch let go of on a frame, of the vertices or the indices or both, given back once the frames in flight then
		// are done.
		struct Retired {
			uint64_t frame = 0;
			uint32_t vertex = 0;
			uint32_t vertices = 0;
			uint32_t index = 0;
			uint32_t indices = 0;
		};
		// A chain made finer, on its way: a worker makes the rest of its piece ready and writes it where it goes, and the
		// next streamFrame after makes the change.
		struct Change {
			// Taken by whoever runs it first: a worker, or a thread waiting for it (streamWait).
			enum State : int { kWaiting, kRunning, kWritten };
			std::atomic<int> state{ kWaiting };
			uint32_t chain = 0; // its place in mStreamed
			Mesh<Vertex3D>* mesh = nullptr;
			uint32_t levels = 1;
			std::array<uint32_t, MeshStreaming::kMostLevels> prefix{};
			std::array<uint32_t, MeshStreaming::kMostLevels> indices{};
			uint32_t from = 0; // the level held as it began (`levels`: none)
			uint32_t to = 0;
			// Where the piece lies once made, and whether each part comes there by a copy of what it holds (else it grows at
			// its end, or there is nothing to copy).
			uint32_t vertex = 0;
			uint32_t index = 0;
			bool movesVertices = false;
			bool movesIndices = false;
			uint64_t bytes = 0;  // what it writes
			bool written = false; // its bytes asked written into the buffers (under mWriteMutex)
		};
		// Bytes moved on the device: runs of vertices and of indices from one set of buffers into another, or the same.
		using Run = MeshStreaming::Run;
		struct Move {
			std::array<Render::BufferHandle, VertexStreams::kCount> fromStreams{};
			std::array<Render::BufferHandle, VertexStreams::kCount> toStreams{};
			Render::BufferHandle fromIndices;
			Render::BufferHandle toIndices;
			std::vector<Run> vertices;
			std::vector<Run> indices;
		};
		// How a refine finds its room.
		enum class Room { Taken, Wait, NoRoom };

		static bool streamed(const Mesh<Vertex3D>& mesh);
		// Where `vertices` and `indices` of what is put up for good go, nearest the buffers' start: the buffers made larger
		// where none is free that long. False past 2^32 of either, nothing taken.
		bool takeWhole(size_t vertices, size_t indices, uint32_t& vertex, uint32_t& index, bool spare);
		// Where the coarsest levels of chains put up go, as one range of each: the buffers made larger where none is free
		// that long.
		bool takeRoots(size_t vertices, size_t indices, uint32_t& vertex, uint32_t& index);
		// `count` units of the vertices' or the indices', the best fit (nearest the start with `first`): the buffer made
		// larger where none is free that long. False past 2^32.
		bool take(bool vertices, uint64_t count, bool first, bool spare, uint64_t& at);
		// The buffer made larger so the free range at its end holds `count` (a quarter more with `spare`), and as large as
		// roomWanted asks, a quarter larger at least -- no larger than the budget leaves it (roomMost) unless what it holds
		// and is asked for is, and for the plan alone (`count` 0) not by a step under an eighth; the other made at first
		// where neither is yet. False past 2^32.
		bool grow(bool vertices, uint64_t count, bool spare);
		// Once a plan was made or a stretch given back since: a buffer half as large again as roomWanted, and a few MiB more,
		// or both past the budget together where roomWanted is inside it, made as roomWanted asks, laid again.
		void shrink();
		// The most units a buffer is made: what the budget (streamPlan) leaves of the other as it is; no bound while no plan
		// names a budget.
		uint64_t roomMost(bool vertices) const;
		// What the buffers hold once the plan is made, or hold now with `vertices` and `indices` more, whichever is more, and
		// an eighth more: what they are made as large as.
		std::pair<uint64_t, uint64_t> roomWanted(uint64_t vertices, uint64_t indices) const;
		// The buffers made `vertexRoom` and `indexRoom` long at least, those whose length changes or that are asked a free
		// range of `vertexAsk` and `indexAsk` at their end laid again so (layAgain): new ones, filled from the old ones on the
		// device (recordMoves).
		void resize(uint64_t vertexRoom, uint64_t indexRoom, uint64_t vertexAsk = 0, uint64_t indexAsk = 0);
		// The vertices' or the indices' laid again for a buffer made anew, `want` long at least and a free range of `ask`
		// at its end: what is put up for good where it is, every chain's piece -- with the part a change on its way writes
		// -- laid anew around it, the largest first (MeshStreaming::layAgain); the runs copying them from the old buffer,
		// and what lay there taken where it lies now: the pieces', the changes', the free ranges. What was let go of stays
		// in the old buffer alone. The new buffer's length.
		uint64_t layAgain(bool vertices, uint64_t want, uint64_t ask, std::vector<Run>& runs);
		// Where a refine of `chain` to `level` goes: its piece's end where that is free, else a range it is moved to; none
		// (Wait) while what is let go of or moved out of the way makes room in a few frames, or where the free ranges
		// together would hold it (mShort: a stretch cleared at the frame's end for all such); the buffer made larger where
		// not.
		Room roomFor(Streamed& chain, uint32_t level, Change& change);
		// A stretch of `count` units of the vertices' or the indices' made free: its pieces moved out (each a copy on the
		// device, its entries told), the stretch let go of whole. False where none can be.
		bool clear(bool vertices, uint64_t count);
		// The pieces of either that may be moved now: no change on its way, not come where it is this frame.
		std::vector<MeshStreaming::Piece> movable(bool vertices, std::vector<uint32_t>& chains) const;
		// `mesh` put up at `vertex` and `index` (roomAtLoad's room): its data, its table entries, a streamed chain's record,
		// and what goes into the buffers appended to `vertices` and `indices`.
		void place(Mesh<Vertex3D>* mesh, RenderMeshData& data, uint32_t vertex, uint32_t index, std::vector<Vertex3D>& vertices,
			std::vector<uint32_t>& indices);
		// Its table entries as it holds its levels now, told to takeChanged.
		void writeEntries(const Streamed& chain);
		// Made finer: room found, the change on its way. False where it waits for room.
		bool refine(Streamed& chain, uint32_t level);
		// A change made ready by whoever runs it: its vertices and indices from the mesh, written where they go.
		void makeReady(Change& change);
		// The changes made ready made: each chain's piece where its change put it, moved there by a copy where it was moved.
		void makeReadyChanges();
		void coarsen(Streamed& chain, uint32_t level);
		void retire(uint32_t vertex, uint32_t vertices, uint32_t index, uint32_t indices);
		// A copy on the device in the buffers as they are now, from `from` to `to`, `count` units of the vertices' or the
		// indices'.
		void copyWithin(bool vertices, uint64_t from, uint64_t to, uint64_t count);
		// The frame's table taken (takeChanged): the moves asked till now are its, the buffers they fill drawn from in it,
		// and its entries kept as they are while they change after (drawnEntry). Under mMutex.
		void seal();
		// `count` vertices into the streams from vertex `first` on, and indices; under mWriteMutex.
		void writeVertices(size_t first, const Vertex3D* vertices, size_t count) const;
		void writeIndices(size_t first, const uint32_t* indices, size_t count) const;

		std::mutex mMutex;
		// What writes the buffers -- the device's thread putting meshes up, the workers making changes ready -- one at a time,
		// as the RHI asks, and the buffers swapped under it.
		mutable std::mutex mWriteMutex;
		std::unordered_map<Mesh<Vertex3D>*, RenderMeshData> mMeshVAO;
		std::vector<GpuMesh> mMeshTable{ 1 };

		// What is written: the buffers as last made.
		Render::BufferHandle mStreams[VertexStreams::kCount];
		Render::BufferHandle mIndexBuffer;
		// What the frame draws from: the same as the frame's table was taken (seal).
		std::array<Render::BufferHandle, VertexStreams::kCount> mBoundStreams{};
		Render::BufferHandle mBoundIndices;
		// Since the frame's table was taken: whether its moves are still to be recorded, how many of mMoves and mMovedFrom
		// are its, the table's length then, and its entries changed since as they were.
		bool mSealed = false;
		size_t mSealedMoves = 0;
		size_t mSealedFrom = 0;
		size_t mSealedCount = 0;
		std::unordered_map<uint32_t, GpuMesh> mDrawnBefore;
		// The ranges initMeshes took and writes once it has all its room, by buffer (vertices, indices): never copied by a
		// buffer laid again meanwhile.
		std::array<MeshStreaming::Piece, 2> mUnwritten{};
		uint64_t mVertexRoom = 0;
		uint64_t mIndexRoom = 0;
		MeshStreaming::FreeRanges mFreeVertices;
		MeshStreaming::FreeRanges mFreeIndices;
		// What the meshes held whole take, and what the meshes take once the last plan is made.
		uint64_t mWholeVertices = 0;
		uint64_t mWholeIndices = 0;
		uint64_t mPlannedVertices = 0;
		uint64_t mPlannedIndices = 0;
		// The bytes the last plan gave the two buffers together.
		uint64_t mBudget = UINT64_MAX;
		uint32_t mNextMeshId = 1;
		uint64_t mResized = 0;
		uint64_t mClearings = 0;
		uint64_t mSentBytes = 0;
		uint64_t mMovedBytes = 0;
		// By buffer (vertices, indices): the frame a refine first found no room on and waited for what was let go of, 0 while
		// none waits; the frame a stretch cleared is given back by, 0 while none is; and the room the frame's refines found
		// none of though as much is free, one stretch cleared for all of them at the frame's end.
		std::array<uint64_t, 2> mWaitSince{};
		std::array<uint64_t, 2> mClearedBy{};
		std::array<uint64_t, 2> mShort{};
		bool mShrinkCheck = false;
		uint32_t mFramesInFlight = 2;
		std::vector<Move> mMoves;
		std::vector<Render::BufferHandle> mMovedFrom;
		// The buffers the last frame's list copied from, let go of at the next (a backend may look them up as it sends the
		// list); the RHI keeps them until the frames that read them are done.
		std::vector<Render::BufferHandle> mCopiedFrom;

		std::vector<Streamed> mStreamed;
		std::unordered_map<uint32_t, uint32_t> mStreamedOf; // a chain's full level id -> its place in mStreamed
		std::vector<Retired> mRetired;
		std::vector<std::shared_ptr<Change>> mOnTheirWay;
		// The last plan's changes not made yet, in the order to make them: a chain's full level id and the level.
		std::vector<std::pair<uint32_t, uint32_t>> mChanges;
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
