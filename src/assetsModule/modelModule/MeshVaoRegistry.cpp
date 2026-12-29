#include "MeshVaoRegistry.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <tuple>
#include <unordered_set>

#include "ClusterMesh.h"
#include "MeshLod.h"
#include "MeshStreaming.h"

#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceThread.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE {
	namespace {
		// The metres one unit of the mesh's first UV spans on it: the root of its triangles' area over their UVs' area,
		// each summed over the mesh. 0 where its UVs cover nothing.
		float uvMetres(const Mesh<Vertex3D>& mesh) {
			double world = 0.0;
			double uv = 0.0;
			const auto v = mesh.vertices.read();
			for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
				const unsigned a = mesh.indices[i];
				const unsigned b = mesh.indices[i + 1];
				const unsigned c = mesh.indices[i + 2];
				if (a >= v.size() || b >= v.size() || c >= v.size()) {
					continue;
				}
				const double e1[3] = { v[b].position.x - v[a].position.x, v[b].position.y - v[a].position.y, v[b].position.z - v[a].position.z };
				const double e2[3] = { v[c].position.x - v[a].position.x, v[c].position.y - v[a].position.y, v[c].position.z - v[a].position.z };
				const double cross[3] = { e1[1] * e2[2] - e1[2] * e2[1], e1[2] * e2[0] - e1[0] * e2[2], e1[0] * e2[1] - e1[1] * e2[0] };
				world += 0.5 * std::sqrt(cross[0] * cross[0] + cross[1] * cross[1] + cross[2] * cross[2]);
				const double u1 = v[b].texCoords.x - v[a].texCoords.x;
				const double w1 = v[b].texCoords.y - v[a].texCoords.y;
				const double u2 = v[c].texCoords.x - v[a].texCoords.x;
				const double w2 = v[c].texCoords.y - v[a].texCoords.y;
				uv += 0.5 * std::abs(u1 * w2 - w1 * u2);
			}
			return uv > 0.0 ? static_cast<float>(std::sqrt(world / uv)) : 0.f;
		}

		// The table's length on the device for `count` entries: half as many again to grow by.
		size_t tableCapacity(const size_t count) {
			return (std::max)(count + count / 2, size_t{ 1024 });
		}

		Render::BufferDesc tableDesc(const size_t capacity) {
			Render::BufferDesc desc;
			desc.usage = Render::BufferUsage::Storage;
			desc.cpuAccess = Render::CpuAccess::None;
			desc.size = capacity * sizeof(GpuMesh);
			desc.debugName = "MeshVaoRegistry mesh table";
			desc.always = "every cull reads it";
			return desc;
		}

		void sphereOf(const ClusterSphere& sphere, vec4& out) {
			out[0] = sphere.centre[0];
			out[1] = sphere.centre[1];
			out[2] = sphere.centre[2];
			out[3] = sphere.radius;
		}
	}

	ClusterPoolPart clusterPoolPart(const ClusterMesh& clusters, const uint32_t meshId, const uint32_t firstCluster, const uint32_t firstNode,
		const uint32_t firstVertex, const uint32_t firstTriangle, const uint32_t firstSkin, const uint32_t vertexBase,
		const float detail) {
		ClusterPoolPart part;
		const bool skinned = clusters.skinned;
		// A skinned mesh's records of bones first, then each run of its bones once, where it lands among the pool's words.
		std::unordered_map<uint64_t, uint32_t> lists;
		const auto listOf = [&](const ClusterBones& run) -> uint32_t {
			if (run.count == 0) {
				return 0u;
			}
			const auto [it, fresh] = lists.try_emplace(uint64_t{ run.first } << 32 | run.count, 0u);
			if (fresh) {
				it->second = firstSkin + static_cast<uint32_t>(part.skins.size());
				part.skins.push_back(run.count);
				part.skins.insert(part.skins.end(), clusters.bones.begin() + run.first, clusters.bones.begin() + run.first + run.count);
			}
			return it->second;
		};
		if (skinned) {
			part.skins.resize(4 * clusters.clusters.size(), 0u);
			// Counted round 2^32: the first cluster's record at firstSkin.
			part.clusterSkin = firstSkin - 4u * firstCluster;
		}
		part.clusters.reserve(clusters.clusters.size());
		for (size_t i = 0; i < clusters.clusters.size(); ++i) {
			const Cluster& cluster = clusters.clusters[i];
			SfeCluster record{};
			sphereOf(cluster.bounds, record.bounds);
			for (int a = 0; a < 3; ++a) {
				record.cone[a] = cluster.coneAxis[a];
			}
			record.cone[3] = cluster.coneCutoff;
			// The mesh as it is errs by nothing; a root is replaced by nothing (ClusterSelect's clusterGroupPixels).
			if (cluster.self != ClusterMesh::kNoGroup) {
				sphereOf(clusters.groups[cluster.self].lodBounds, record.lodSelf);
				record.selfError = noticedError(clusters.groups[cluster.self].error, detail);
				record.selfLost = clusters.groups[cluster.self].lost;
			}
			else {
				sphereOf(cluster.bounds, record.lodSelf);
			}
			if (cluster.parent != ClusterMesh::kNoGroup) {
				sphereOf(clusters.groups[cluster.parent].lodBounds, record.lodParent);
				record.parentError = noticedError(clusters.groups[cluster.parent].error, detail);
				record.parentLost = clusters.groups[cluster.parent].lost;
			}
			else {
				sphereOf(cluster.bounds, record.lodParent);
				record.parentError = ClusterMesh::kNever;
				record.parentLost = ClusterMesh::kNever;
			}
			// A skinned mesh's vertex list begins with the mesh's first vertex in the streams; a rigid one's is the mesh's own.
			if (skinned) {
				record.firstVertex = firstVertex + static_cast<uint32_t>(part.vertices.size());
				part.vertices.push_back(vertexBase);
				part.vertices.insert(part.vertices.end(), clusters.vertices.begin() + cluster.firstVertex,
					clusters.vertices.begin() + cluster.firstVertex + cluster.vertexCount);
			}
			else {
				record.firstVertex = firstVertex + cluster.firstVertex;
			}
			record.firstTriangle = firstTriangle + cluster.firstTriangle;
			record.triangleCount = cluster.triangleCount;
			record.mesh = meshId;
			part.clusters.push_back(record);
			if (skinned) {
				const uint32_t own = listOf(cluster.bones);
				const uint32_t self = cluster.self != ClusterMesh::kNoGroup ? listOf(clusters.groups[cluster.self].bones) : own;
				const uint32_t parent = cluster.parent != ClusterMesh::kNoGroup ? listOf(clusters.groups[cluster.parent].bones) : 0u;
				part.skins[4 * i] = own;
				part.skins[4 * i + 1] = self;
				part.skins[4 * i + 2] = parent;
				part.skins[4 * i + 3] = cluster.bones.count == 1 ? 1u : 0u;
			}
		}
		part.nodes.reserve(clusters.nodes.size());
		for (const auto& node : clusters.nodes) {
			SfeClusterNode record{};
			sphereOf(node.bounds, record.bounds);
			sphereOf(node.lodBounds, record.lodBounds);
			record.parentError = node.parentError < ClusterMesh::kNever ? noticedError(node.parentError, detail) : node.parentError;
			record.parentLost = node.parentLost;
			record.first = (node.leaf ? firstCluster : firstNode) + node.first;
			record.count = node.count;
			record.leaf = node.leaf;
			if (skinned) {
				record.bones = listOf(node.bones);
				record.lodBones = listOf(node.lodBones);
			}
			part.nodes.push_back(record);
		}
		if (!skinned) {
			part.vertices = clusters.vertices;
		}
		part.triangles.resize(clusters.triangles.size() / 3);
		for (size_t t = 0; t < part.triangles.size(); ++t) {
			part.triangles[t] = uint32_t{ clusters.triangles[3 * t] } | uint32_t{ clusters.triangles[3 * t + 1] } << 8
				| uint32_t{ clusters.triangles[3 * t + 2] } << 16;
		}
		// The walk a tier at a time from the root, as the cluster pass takes it: the most nodes one holds.
		std::vector<uint32_t> tier;
		if (!clusters.nodes.empty()) {
			tier.push_back(0);
		}
		while (!tier.empty()) {
			part.widestTier = (std::max)(part.widestTier, static_cast<uint32_t>(tier.size()));
			std::vector<uint32_t> next;
			for (const uint32_t n : tier) {
				const auto& node = clusters.nodes[n];
				if (!node.leaf) {
					for (uint32_t c = node.first; c < node.first + node.count; ++c) {
						next.push_back(c);
					}
				}
			}
			tier = std::move(next);
		}
		return part;
	}

	const RenderMeshData& MeshVaoRegistry::get(Mesh<Vertex3D>* mesh) {
		assert(mesh);
		return initMesh(mesh);
	}

	const RenderMeshData& MeshVaoRegistry::initMesh(Mesh<Vertex3D>* mesh) {
		assert(mesh);
		{
			std::lock_guard lock(mMutex);
			const auto& data = mMeshVAO[mesh];
			if ((mesh->vertices.empty() && mesh->indices.empty()) || data.meshId != 0) {
				return data;
			}
		}
		initMeshes({ mesh });
		std::lock_guard lock(mMutex);
		return mMeshVAO[mesh];
	}

	struct MeshVaoRegistry::Ready {
		Mesh<Vertex3D>* mesh = nullptr;
		bool streamed = false;
		GpuMesh entry{}; // but for where it lies
		// Its vertices, kept unpacked till it is up where they are read again: held whole, or hanging from bones.
		VertexList<Vertex3D>::Read own;
		// A streamed chain's: the vertices each level reaches in level order, and its coarsest one's vertices and indices so.
		std::vector<uint32_t> prefix;
		std::vector<Vertex3D> rootVertices;
		std::vector<uint32_t> rootIndices;
		// What it takes as it is put up, and where that starts among the batch's meshes held as it is.
		MeshPool::Place at;
		size_t vertices = 0;
		size_t indices = 0;
	};

	// Those held whole back to back in one range of each buffer, nearest the start, and the streamed chains' coarsest levels
	// in another -- each one's piece from then on --, so the buffers are made larger once for all of them and each range goes
	// up as one write. Put up one by one, a terrain's thousand chunks took seconds.
	struct MeshVaoRegistry::Batch {
		struct Run {
			std::vector<Vertex3D> vertices;
			std::vector<uint32_t> indices;
			// Whether the offsets in it fit the uint32 of RenderMeshData, the mesh table and the draw commands.
			bool fits = true;
		};
		std::vector<Ready> meshes;
		Run whole;
		Run roots;
	};

	void MeshVaoRegistry::initMeshes(const std::vector<Mesh<Vertex3D>*>& meshes) {
		std::vector<Mesh<Vertex3D>*> pending;
		{
			std::lock_guard lock(mMutex);
			std::unordered_set<const Mesh<Vertex3D>*> seen;
			for (auto* mesh : meshes) {
				if (!(mesh->vertices.empty() && mesh->indices.empty()) && mMeshVAO[mesh].meshId == 0 && seen.insert(mesh).second) {
					pending.push_back(mesh);
				}
			}
		}
		// As many at a time as unpack to this many vertices, a hundred megabytes of them: a scene's models all at once would
		// take gigabytes.
		constexpr size_t kMostUnpacked = size_t{ 1 } << 20;
		size_t unpacked = 0;
		for (const auto* mesh : pending) {
			unpacked += mesh->vertices.size();
		}
		if (unpacked > kMostUnpacked) {
			std::vector<std::pair<size_t, size_t>> rooms(pending.size());
			Tasks::forEach(pending.size(), [&](const size_t i) { rooms[i] = roomAtLoad(*pending[i]); });
			size_t vertices = 0;
			size_t indices = 0;
			for (const auto& [roomVertices, roomIndices] : rooms) {
				vertices += roomVertices;
				indices += roomIndices;
			}
			reserve(vertices, indices);
		}
		for (size_t next = 0; next < pending.size();) {
			Batch batch;
			for (size_t taken = 0; next < pending.size() && (batch.meshes.empty() || taken + pending[next]->vertices.size() <= kMostUnpacked); ++next) {
				taken += pending[next]->vertices.size();
				batch.meshes.emplace_back().mesh = pending[next];
			}
			Tasks::forEach(batch.meshes.size(), [&](const size_t i) { makeReady(batch.meshes[i]); }, 1, "Meshes ready");
			layOut(batch);
			// The shared buffers are made and given out on the device's thread only (Render::DeviceThread): the buffers made
			// larger and the moves they record touch state the frame being recorded reads. Queued before the workers stop, it is
			// run before they are gone; once they stop, none is queued.
			Render::DeviceThread::run([this, &batch] { putUp(batch); }, "Mesh upload");
		}
	}

	void MeshVaoRegistry::putUp(Batch& batch) {
		std::unique_lock lock(mMutex);
		// One put up meanwhile, by another thread that drew it first: the rest laid again without it, the lock let go of, as
		// this thread does what is queued for it while it waits.
		while (std::erase_if(batch.meshes, [&](const Ready& ready) { return mMeshVAO[ready.mesh].meshId != 0; }) > 0) {
			lock.unlock();
			layOut(batch);
			lock.lock();
		}
		if (batch.meshes.empty()) {
			return;
		}
		// Nothing is put up while the pool is laid again: the table and the pieces it lays are read by its worker as they are.
		mPool.finish();
		// Past what the offsets hold the meshes are left unuploaded (meshId 0, never drawn) instead of wrapping onto the start
		// of the buffers.
		const bool fits = batch.whole.fits && batch.roots.fits;
		const MeshPool::Units whole{ static_cast<uint32_t>(batch.whole.vertices.size()), static_cast<uint32_t>(batch.whole.indices.size()) };
		const MeshPool::Units roots{ static_cast<uint32_t>(batch.roots.vertices.size()), static_cast<uint32_t>(batch.roots.indices.size()) };
		MeshPool::Place wholeAt;
		MeshPool::Place rootAt;
		// What is taken is written once all is: a buffer made larger in between -- the roots' room made after the whole
		// meshes' was taken -- copies none of it, or the old buffer's bytes would land on the written ones.
		const bool wholeTaken = whole.none() || (fits && mPool.takeWhole(whole, wholeAt, true));
		if (wholeTaken) {
			mPool.unwritten(wholeAt, whole);
		}
		const bool rootsTaken = roots.none() || (fits && mPool.takeRoots(roots, rootAt));
		mPool.unwritten({}, {});
		if (!wholeTaken || !rootsTaken) {
			const auto& run = wholeTaken ? batch.roots : batch.whole;
			LogsModule::Logger::LOG_ERROR("MeshVaoRegistry: shared buffers are full (%zu vertices, %zu indices more), meshes not uploaded",
				run.vertices.size(), run.indices.size());
		}
		// In the order asked: their ids one after another as they were.
		for (const auto& ready : batch.meshes) {
			if (ready.streamed ? rootsTaken : wholeTaken) {
				const auto& start = ready.streamed ? rootAt : wholeAt;
				place(ready, { start.vertex + ready.at.vertex, start.index + ready.at.index });
			}
		}
		if (wholeTaken) {
			mPool.write(wholeAt, batch.whole.vertices.data(), batch.whole.vertices.size(), batch.whole.indices.data(), batch.whole.indices.size());
		}
		if (rootsTaken) {
			mPool.write(rootAt, batch.roots.vertices.data(), batch.roots.vertices.size(), batch.roots.indices.data(), batch.roots.indices.size());
		}
	}

	void MeshVaoRegistry::reserve(const size_t vertices, const size_t indices) {
		if (!Render::DeviceThread::here()) {
			Render::DeviceThread::run([vertices, indices] { MeshVaoRegistry::instance()->reserve(vertices, indices); }, "Mesh room");
			return;
		}
		std::unique_lock lock(mMutex);
		constexpr size_t most = UINT32_MAX;
		mPool.reserve({ static_cast<uint32_t>((std::min)(vertices, most)), static_cast<uint32_t>((std::min)(indices, most)) });
	}

	bool MeshVaoRegistry::streamed(const Mesh<Vertex3D>& mesh) {
		// A chain drawn by its clusters reads its vertices by the mesh's own numbers (ClusterPoolPart): laid as it is, whole.
		return !mesh.lodIndices.empty() && mesh.lodIndices.size() < MeshStreaming::kMostLevels && !(mesh.clusters && *mesh.clusters)
			&& MeshStreaming::on();
	}

	std::pair<size_t, size_t> MeshVaoRegistry::roomAtLoad(const Mesh<Vertex3D>& mesh) {
		if (!streamed(mesh)) {
			size_t indices = mesh.indices.size();
			for (const auto& level : mesh.lodIndices) {
				indices += level.size();
			}
			return { mesh.vertices.size(), indices };
		}
		// Its coarsest level's: the vertices its indices name, once each.
		const auto& coarsest = mesh.lodIndices.back();
		std::vector<bool> named(mesh.vertices.size(), false);
		size_t vertices = 0;
		for (const uint32_t index : coarsest) {
			if (index < named.size() && !named[index]) {
				named[index] = true;
				++vertices;
			}
		}
		return { vertices, coarsest.size() };
	}

	void MeshVaoRegistry::recordMoves(const Render::CommandListHandle cmd) {
		std::vector<MeshPool::Move> moves;
		std::vector<Render::BufferHandle> left;
		{
			std::lock_guard lock(mMutex);
			if (!mPool.sealed()) {
				seal();
			}
			mPool.takeMoves(moves, left);
		}
		mPool.recordMoves(cmd, moves, std::move(left));
	}

	namespace {
		// The box round a mesh's vertices, into its table entry.
		void boundsOf(const Mesh<Vertex3D>& mesh, GpuMesh& entry) {
			if (mesh.vertices.empty()) {
				return;
			}
			const auto vertices = mesh.vertices.read();
			for (int i = 0; i < 3; ++i) {
				entry.boundsMin[i] = entry.boundsMax[i] = vertices.front().position[i];
			}
			for (const auto& v : vertices) {
				for (int i = 0; i < 3; ++i) {
					entry.boundsMin[i] = (std::min)(entry.boundsMin[i], v.position[i]);
					entry.boundsMax[i] = (std::max)(entry.boundsMax[i], v.position[i]);
				}
			}
		}
	}

	void MeshVaoRegistry::makeReady(Ready& ready) {
		const auto& mesh = *ready.mesh;
		const auto own = mesh.vertices.read();
		const bool skinned = std::any_of(own.begin(), own.end(), VertexStreams::onBones);
		auto& entry = ready.entry;
		entry.indexCount = static_cast<uint32_t>(mesh.indices.size());
		entry.vertexCount = static_cast<uint32_t>(mesh.vertices.size());
		boundsOf(mesh, entry);
		if (skinned) {
			entry.skinned = mesh.poseBounds ? 1 + mesh.poseBounds : 1;
		}
		entry.lodCount = 1u + static_cast<uint32_t>(mesh.lodIndices.size());
		entry.uvMetres = uvMetres(mesh);
		entry.oneSided = mesh.oneSided ? 1u : 0u;
		for (size_t level = 0; level < mesh.lodErrors.size() && level < kSfeMeshLodErrors; ++level) {
			entry.lodErrors[level] = noticedError(mesh.lodErrors[level], mesh.detail);
		}
		for (size_t level = 0; level < mesh.lodLost.size() && level < kSfeMeshLodErrors; ++level) {
			entry.lodLost[level] = mesh.lodLost[level];
		}

		ready.streamed = streamed(mesh);
		if (!ready.streamed) {
			std::tie(ready.vertices, ready.indices) = roomAtLoad(mesh);
		}
		else {
			// Its coarsest level, its piece as it is put up, in level order.
			auto order = MeshLevelWork::levelOrder(mesh);
			const uint32_t coarsest = entry.lodCount - 1;
			ready.rootVertices.reserve(order.prefix[coarsest]);
			for (uint32_t place = 0; place < order.prefix[coarsest]; ++place) {
				ready.rootVertices.push_back(own[order.vertices[place]]);
			}
			MeshStreaming::remap(order, MeshLevelWork::levelIndices(mesh, coarsest), ready.rootIndices);
			ready.vertices = ready.rootVertices.size();
			ready.indices = ready.rootIndices.size();
			ready.prefix = std::move(order.prefix);
		}
		if (!ready.streamed || skinned) {
			ready.own = own;
		}
	}

	void MeshVaoRegistry::layOut(Batch& batch) {
		size_t vertices[2] = {};
		size_t indices[2] = {};
		for (auto& ready : batch.meshes) {
			ready.at = { static_cast<uint32_t>(vertices[ready.streamed]), static_cast<uint32_t>(indices[ready.streamed]) };
			vertices[ready.streamed] += ready.vertices;
			indices[ready.streamed] += ready.indices;
		}
		for (const bool streamed : { false, true }) {
			auto& run = streamed ? batch.roots : batch.whole;
			run.fits = (std::max)(vertices[streamed], indices[streamed]) <= UINT32_MAX;
			run.vertices.resize(run.fits ? vertices[streamed] : 0);
			run.indices.resize(run.fits ? indices[streamed] : 0);
		}
		Tasks::forEach(batch.meshes.size(), [&](const size_t i) {
			const auto& ready = batch.meshes[i];
			auto& run = ready.streamed ? batch.roots : batch.whole;
			if (!run.fits) {
				return;
			}
			auto index = run.indices.begin() + ready.at.index;
			if (ready.streamed) {
				std::copy(ready.rootVertices.begin(), ready.rootVertices.end(), run.vertices.begin() + ready.at.vertex);
				std::copy(ready.rootIndices.begin(), ready.rootIndices.end(), index);
				return;
			}
			std::copy(ready.own.begin(), ready.own.end(), run.vertices.begin() + ready.at.vertex);
			index = std::copy(ready.mesh->indices.begin(), ready.mesh->indices.end(), index);
			for (const auto& level : ready.mesh->lodIndices) {
				index = std::copy(level.begin(), level.end(), index);
			}
		});
	}

	void MeshVaoRegistry::place(const Ready& ready, const MeshPool::Place at) {
		auto* mesh = ready.mesh;
		auto& data = mMeshVAO[mesh];
		data.meshId = mNextMeshId++;
		data.firstVertex = at.vertex;
		data.firstIndex = at.index;
		data.vertexCount = static_cast<uint32_t>(mesh->vertices.size());
		data.indexCount = static_cast<uint32_t>(mesh->indices.size());
		data.lodCount = 1u + static_cast<uint32_t>(mesh->lodIndices.size());
		data.oneSided = mesh->oneSided;
		data.skinned = ready.entry.skinned != 0;
		if (data.skinned) {
			addSkins(*mesh);
		}

		GpuMesh entry = ready.entry;
		entry.firstIndex = data.firstIndex;
		entry.firstVertex = data.firstVertex;

		if (!ready.streamed) {
			addClusters(*mesh, data, entry);
			mMeshTable.push_back(entry);
			// One id per level, consecutive, so a caller holding the full detail id reaches the rest by adding to
			// it. Bounds and skinning are the mesh's own and do not change with the level.
			uint32_t levelFirstIndex = data.firstIndex + data.indexCount;
			for (size_t level = 0; level < mesh->lodIndices.size(); ++level) {
				GpuMesh coarse = entry;
				// A coarser level is drawn whole: its mesh's clusters are the first level's.
				coarse.clusterRoot = kSfeNoClusters;
				coarse.firstIndex = levelFirstIndex;
				coarse.indexCount = static_cast<uint32_t>(mesh->lodIndices[level].size());
				coarse.lodIndex = static_cast<uint32_t>(level) + 1u;
				levelFirstIndex += coarse.indexCount;
				mMeshTable.push_back(coarse);
				++mNextMeshId;
			}
			return;
		}

		// Streamed: its coarsest level here, its piece, in level order; the finer ones as the plan asks (streamFrame).
		Streamed chain;
		chain.mesh = mesh;
		chain.meshId = data.meshId;
		chain.levels = data.lodCount;
		for (uint32_t level = 0; level < chain.levels; ++level) {
			chain.prefix[level] = ready.prefix[level];
			chain.indices[level] = static_cast<uint32_t>(MeshLevelWork::levelIndices(*mesh, level).size());
		}
		const uint32_t coarsest = chain.levels - 1;
		chain.held = coarsest;
		chain.heldSince = mPool.frame();
		chain.piece = mPool.addPiece(at, chain.units(coarsest));
		for (uint32_t level = 0; level < chain.levels; ++level) {
			GpuMesh one = entry;
			one.lodIndex = level;
			mMeshTable.push_back(one);
		}
		mNextMeshId += coarsest;
		const auto index = static_cast<uint32_t>(mStreamed.size());
		mStreamedOf[chain.meshId] = index;
		if (mChainOf.size() <= chain.piece) {
			mChainOf.resize(chain.piece + 1);
		}
		mChainOf[chain.piece] = index;
		mStreamed.push_back(chain);
		writeEntries(mStreamed.back());
	}

	uint32_t MeshVaoRegistry::Streamed::pinned() const {
		for (uint32_t level = 0; level < levels; ++level) {
			if (holds[level] > 0) {
				return level;
			}
		}
		return MeshStreaming::kMostLevels;
	}

	uint32_t MeshVaoRegistry::Streamed::pieceIndices(const uint32_t level) const {
		uint32_t count = 0;
		for (uint32_t l = level; l < levels; ++l) {
			count += indices[l];
		}
		return count;
	}

	void MeshVaoRegistry::entriesOf(const Streamed& chain, const MeshPool::Place at, GpuMesh* entries) {
		const bool holding = chain.held < chain.levels;
		for (uint32_t level = 0; level < chain.levels; ++level) {
			auto& entry = entries[level];
			entry.lodHeld = chain.held;
			entry.vertexCount = chain.prefix[level];
			entry.indexCount = chain.indices[level];
			if (holding) {
				// A level finer than held, which no copy is drawn at (lodHeld), where the finest held lies.
				entry.firstVertex = at.vertex;
				entry.firstIndex = at.index + chain.pieceIndices((std::max)(level, chain.held) + 1);
			}
			else {
				entry.firstVertex = 0;
				entry.firstIndex = 0;
			}
		}
	}

	void MeshVaoRegistry::changing(const uint32_t first, const uint32_t count) {
		// As the frame being drawn has it, where it was sent up with it -- all of them in the table as it was, where the pool
		// was laid again since.
		if (!mDrawn) {
			for (uint32_t id = first; id < first + count; ++id) {
				if (id < mSealedCount) {
					mDrawnBefore.emplace_back(id, mMeshTable[id]);
				}
			}
			mDrawnSorted = false;
		}
		mChanged.emplace_back(first, count);
	}

	void MeshVaoRegistry::writeEntries(const Streamed& chain) {
		changing(chain.meshId, chain.levels);
		entriesOf(chain, mPool.piece(chain.piece).at, &mMeshTable[chain.meshId]);
	}

	void MeshVaoRegistry::reshape(Mesh<Vertex3D>* mesh, std::vector<Vertex3D> vertices, std::vector<float> lodErrors) {
		VertexList<Vertex3D> relaid(std::move(vertices));
		relaid.pack();
		std::lock_guard lock(mMutex);
		if (!mesh || relaid.size() != mesh->vertices.size() || mesh->clusters || mesh->poseBounds != 0) {
			LogsModule::Logger::LOG_ERROR("MeshVaoRegistry: a mesh is not to be reshaped: %s", !mesh ? "none" : mesh->clusters || mesh->poseBounds != 0
				? "drawn by its clusters or its bones" : "its vertices are not as many");
			return;
		}
		mReshaped[mesh] = { std::move(relaid), std::move(lodErrors) };
	}

	void MeshVaoRegistry::makeReshaped() {
		// Written while something is still to be copied to where it lies, it would be copied over.
		if (mReshaped.empty() || !mPool.settled()) {
			return;
		}
		std::erase_if(mReshaped, [&](auto& given) {
			auto& mesh = *given.first;
			const auto put = mMeshVAO.find(given.first);
			const uint32_t id = put == mMeshVAO.end() ? 0u : put->second.meshId;
			const auto streamedAs = mStreamedOf.find(id);
			auto* chain = id != 0 && streamedAs != mStreamedOf.end() ? &mStreamed[streamedAs->second] : nullptr;
			// A worker reads its vertices for the finer level it makes ready.
			if (chain && chain->busy) {
				return false;
			}
			mesh.vertices = std::move(given.second.vertices);
			mesh.lodErrors = std::move(given.second.lodErrors);
			const auto own = mesh.vertices.read();
			// Not put up yet, it is as it is then.
			if (id == 0) {
				return true;
			}
			if (!chain) {
				mPool.write({ put->second.firstVertex, put->second.firstIndex }, own.data(), own.size(), nullptr, 0);
			}
			else if (chain->held < chain->levels) {
				const auto order = MeshLevelWork::levelOrder(mesh);
				std::vector<Vertex3D> held;
				held.reserve(chain->prefix[chain->held]);
				for (uint32_t place = 0; place < chain->prefix[chain->held]; ++place) {
					held.push_back(own[order.vertices[place]]);
				}
				mPool.write(mPool.piece(chain->piece).at, held.data(), held.size(), nullptr, 0);
			}
			const uint32_t count = put->second.lodCount;
			changing(id, count);
			GpuMesh box{};
			boundsOf(mesh, box);
			for (uint32_t level = 0; level < count; ++level) {
				auto& entry = mMeshTable[id + level];
				for (int i = 0; i < 3; ++i) {
					entry.boundsMin[i] = box.boundsMin[i];
					entry.boundsMax[i] = box.boundsMax[i];
				}
				for (size_t e = 0; e < mesh.lodErrors.size() && e < kSfeMeshLodErrors; ++e) {
					entry.lodErrors[e] = noticedError(mesh.lodErrors[e], mesh.detail);
				}
			}
			return true;
		});
	}

	bool MeshVaoRegistry::refine(Streamed& chain, const uint32_t level) {
		if (mPool.grow(chain.piece, chain.units(level)) != MeshPool::Room::Taken) {
			return false;
		}
		auto change = std::make_shared<MeshLevelWork::Change>();
		change->chain = mChainOf[chain.piece];
		change->mesh = chain.mesh;
		change->levels = chain.levels;
		change->from = chain.held;
		change->to = level;
		change->growth = mPool.piece(chain.piece).growth;
		const auto& growth = *change->growth;
		change->bytes = uint64_t{ growth.to.vertices - growth.from.vertices } * kVertexBytes + uint64_t{ growth.to.indices - growth.from.indices } * kIndexBytes;
		chain.busy = true;
		chain.going = level;
		mWork.begin(std::move(change));
		return true;
	}

	void MeshVaoRegistry::makeReadyChanges() {
		for (const auto& change : mWork.takeWritten()) {
			auto& chain = mStreamed[change->chain];
			mPool.made(chain.piece);
			chain.held = change->to;
			chain.busy = false;
			chain.heldSince = mPool.frame();
			writeEntries(chain);
		}
	}

	void MeshVaoRegistry::coarsen(Streamed& chain, const uint32_t level) {
		const uint32_t to = (std::min)(level, chain.levels);
		mPool.cut(chain.piece, chain.units(to));
		chain.held = to;
		chain.heldSince = mPool.frame();
		writeEntries(chain);
	}

	void MeshVaoRegistry::streamNeed(const uint32_t* words, const size_t count) {
		std::lock_guard lock(mMutex);
		for (auto& chain : mStreamed) {
			const size_t at = 2 * static_cast<size_t>(chain.meshId);
			chain.need = 0.f;
			chain.seen = 0.f;
			if (at + 1 < count) {
				std::memcpy(&chain.need, &words[at], sizeof(float));
				std::memcpy(&chain.seen, &words[at + 1], sizeof(float));
				chain.need = std::isfinite(chain.need) ? chain.need : 0.f;
				chain.seen = std::isfinite(chain.seen) ? chain.seen : 0.f;
			}
		}
	}

	std::vector<MeshStreaming::Chain> MeshVaoRegistry::streamChains(const double now, const MeshStreaming::Screen screen, std::vector<uint32_t>& ids) {
		std::lock_guard lock(mMutex);
		std::vector<MeshStreaming::Chain> out;
		out.reserve(mStreamed.size());
		ids.clear();
		ids.reserve(mStreamed.size());
		for (auto& chain : mStreamed) {
			MeshStreaming::Chain one;
			one.levels = chain.levels;
			const uint32_t coarsest = chain.levels - 1;
			one.root = chain.prefix[coarsest] * kVertexBytes + uint64_t{ chain.indices[coarsest] } * kIndexBytes;
			for (uint32_t level = 0; level < coarsest; ++level) {
				one.bytes[level] = (chain.prefix[level] - chain.prefix[coarsest]) * kVertexBytes
					+ uint64_t{ chain.pieceIndices(level) - chain.indices[coarsest] } * kIndexBytes;
			}
			const auto& entry = mMeshTable[chain.meshId];
			std::copy_n(entry.lodErrors, kSfeMeshLodErrors, one.errors.begin());
			std::copy_n(entry.lodLost, kSfeMeshLodErrors, one.lost.begin());
			one.need = chain.need;
			one.seen = chain.seen;
			one.held = chain.busy ? chain.going : chain.held;
			one.pinned = chain.pinned();
			// A chain the plan has not seen yet counts as asked for now.
			if (chain.wanted < 0.0) {
				chain.wanted = now;
				chain.asked = now;
			}
			if (MeshStreaming::wantedLevel(one, {}, screen) <= one.held) {
				chain.wanted = now;
			}
			if (one.askedNow()) {
				chain.asked = now;
			}
			one.wanted = chain.wanted;
			one.asked = chain.asked;
			out.push_back(one);
			ids.push_back(chain.meshId);
		}
		return out;
	}

	void MeshVaoRegistry::streamPlan(std::vector<std::pair<uint32_t, uint32_t>> changes, const size_t drops, const uint64_t budget) {
		std::lock_guard lock(mMutex);
		mChanges = std::move(changes);
		mFinerLeft = mChanges.size() - (std::min)(drops, mChanges.size()) + mWork.onTheirWay().size();
		// What the meshes hold once it is made: the buffers are made as large as that.
		std::vector<uint32_t> level(mStreamed.size());
		for (size_t i = 0; i < mStreamed.size(); ++i) {
			level[i] = mStreamed[i].busy ? mStreamed[i].going : mStreamed[i].held;
		}
		for (const auto& [id, asked] : mChanges) {
			const auto it = mStreamedOf.find(id);
			if (it == mStreamedOf.end()) {
				continue;
			}
			// As streamFrame makes it: a chain held by what draws it by itself no coarser than that.
			const auto& chain = mStreamed[it->second];
			level[it->second] = (std::min)({ asked, chain.levels, chain.pinned() });
		}
		std::array<uint64_t, 2> streamed{};
		for (size_t i = 0; i < mStreamed.size(); ++i) {
			streamed[0] += mStreamed[i].pieceVertices(level[i]);
			streamed[1] += mStreamed[i].pieceIndices(level[i]);
		}
		mPool.plan(streamed, budget);
	}

	uint64_t MeshVaoRegistry::streamFrame(const uint64_t bytes, const uint32_t framesInFlight, const size_t most) {
		SFE_PROFILE_ZONE("Mesh streaming frame");
		std::lock_guard lock(mMutex);
		mPool.begin(framesInFlight);
		// While the pool is laid again nothing changes where the pieces lie: the changes made ready and the plan's next ones
		// wait for it.
		if (mPool.laying()) {
			return 0;
		}
		makeReadyChanges();

		uint64_t onTheirWay = 0;
		for (const auto& change : mWork.onTheirWay()) {
			onTheirWay += change->bytes;
		}
		uint64_t begun = 0;
		size_t finer = 0;
		size_t kept = 0;
		bool full = false;
		// Chains changed or tried this frame: each costs the device's thread a little, thousands at once where a view is left
		// or another comes; past `most` the rest wait for the next frames, in the plan's order.
		size_t tried = 0;
		for (size_t i = 0; i < mChanges.size(); ++i) {
			const auto [id, asked] = mChanges[i];
			const auto it = mStreamedOf.find(id);
			if (it == mStreamedOf.end()) {
				continue;
			}
			auto& chain = mStreamed[it->second];
			// Held by what draws it by itself: no coarser than that, finer as the plan asks (wantedLevel).
			const uint32_t level = (std::min)({ asked, chain.levels, chain.pinned() });
			const uint32_t now = chain.busy ? chain.going : chain.held;
			if (level == now && !chain.busy) {
				continue;
			}
			const auto keep = [&] {
				mChanges[kept++] = mChanges[i];
				finer += level < now ? 1 : 0;
			};
			// A chain with a change on its way takes the next once that is made.
			if (chain.busy) {
				if (level != now) {
					keep();
				}
				continue;
			}
			if (tried >= most) {
				keep();
				continue;
			}
			++tried;
			if (level > chain.held) {
				coarsen(chain, level);
				continue;
			}
			const uint64_t cost = (chain.pieceVertices(level) - chain.pieceVertices(chain.held)) * kVertexBytes
				+ uint64_t{ chain.pieceIndices(level) - chain.pieceIndices(chain.held) } * kIndexBytes;
			// No more on its way at once than `bytes`, one at least.
			if (full || (onTheirWay > 0 && onTheirWay + cost > bytes) || !refine(chain, level)) {
				full = full || (onTheirWay > 0 && onTheirWay + cost > bytes);
				keep();
				continue;
			}
			onTheirWay += cost;
			begun += cost;
		}
		mChanges.resize(kept);
		mWork.send();
		mFinerLeft = finer + mWork.onTheirWay().size();
		// One stretch cleared for all the growths short of room, the buffers made larger or laid again where none can be, or
		// laid again smaller; the pieces moved told where they lie.
		mPool.end();
		for (const uint32_t piece : mPool.takeMoved()) {
			writeEntries(mStreamed[mChainOf[piece]]);
		}
		return begun;
	}

	void MeshVaoRegistry::init() {
		mDeviceLife = { "meshes", Render::DeviceLife::Layer::Assets, [this] { letGoOfDevice(); }, [this] { makeOnDevice(); } };
	}

	void MeshVaoRegistry::letGoOfDevice() {
		// Nothing on its way: every level written made, so what a chain holds is what it is said to.
		streamWait();
		std::lock_guard lock(mMutex);
		mPool.finish();
		makeReadyChanges();
		mPool.letGoOfDevice();
		auto* rhi = Engine::instance()->rhi();
		for (auto* buffer : { &mTable, &mLaidTableBuffer }) {
			if (*buffer) {
				rhi->destroyBuffer(*buffer);
			}
			*buffer = {};
		}
		for (const auto buffer : mTablesLeft) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		mTablesLeft.clear();
		mTableCapacity = 0;
		mTableSent = 0;
		mChanged.clear();
		mLaidTableCapacity = 0;
		for (size_t list = 0; list < kClusterLists; ++list) {
			if (mClusterBuffers[list]) {
				rhi->destroyBuffer(mClusterBuffers[list]);
			}
			mClusterBuffers[list] = {};
			mClusterCapacity[list] = 0;
		}
		std::lock_guard pull(mPullMutex);
		mPullBound.clear();
	}

	void MeshVaoRegistry::makeOnDevice() {
		std::lock_guard lock(mMutex);
		mPool.makeOnDevice();
		// Each mesh held whole where it lay: its vertices, then its levels' indices one after another. Whether it streams is
		// how it was laid (a chain of mStreamed), not what Geometry/stream says now: one laid whole before streaming was
		// turned on stays whole, a chain stays a chain.
		for (const auto& [mesh, data] : mMeshVAO) {
			if (data.meshId == 0 || mStreamedOf.contains(data.meshId)) {
				continue;
			}
			std::vector<uint32_t> indices = mesh->indices;
			for (const auto& level : mesh->lodIndices) {
				indices.insert(indices.end(), level.begin(), level.end());
			}
			mPool.write({ data.firstVertex, data.firstIndex }, mesh->vertices.read().data(), mesh->vertices.size(), indices.data(), indices.size());
		}
		// Each streamed chain's piece as it holds it: the vertices its finest held level reaches in level order, and its levels'
		// indices from the coarsest down to it.
		for (const auto& chain : mStreamed) {
			if (chain.held >= chain.levels) {
				continue;
			}
			const auto& mesh = *chain.mesh;
			const auto order = MeshLevelWork::levelOrder(mesh);
			std::vector<Vertex3D> vertices;
			vertices.reserve(chain.prefix[chain.held]);
			const auto own = mesh.vertices.read();
			for (uint32_t place = 0; place < chain.prefix[chain.held]; ++place) {
				vertices.push_back(own[order.vertices[place]]);
			}
			std::vector<uint32_t> indices;
			for (uint32_t level = chain.levels; level-- > chain.held;) {
				MeshStreaming::remap(order, MeshLevelWork::levelIndices(mesh, level), indices);
			}
			mPool.write(mPool.piece(chain.piece).at, vertices.data(), vertices.size(), indices.data(), indices.size());
		}
		if (!mClusters.empty()) {
			sendList(kClusterRecords, mClusters, 0);
			sendList(kClusterNodes, mClusterNodes, 0);
			sendList(kClusterVertices, mClusterVertices, 0);
			sendList(kClusterTriangles, mClusterTriangles, 0);
			sendList(kClusterSkins, mClusterSkins, 0);
		}
		sendList(kVertexSkins, mVertexSkins.all(), 0);
	}

	void MeshVaoRegistry::streamWait() {
		std::vector<std::shared_ptr<MeshLevelWork::Change>> changes;
		std::shared_ptr<MeshPool::Remake> remake;
		{
			std::lock_guard lock(mMutex);
			changes = mWork.onTheirWay();
			remake = mPool.remaking();
		}
		for (const auto& change : changes) {
			mWork.wait(*change);
		}
		if (remake) {
			mPool.waitFor(*remake);
		}
	}

	Render::BufferHandle MeshVaoRegistry::sendTable() {
		SFE_PROFILE_ZONE("Mesh table sent");
		std::lock_guard lock(mMutex);
		auto* rhi = Engine::instance()->rhi();
		for (const auto buffer : mTablesLeft) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		mTablesLeft.clear();
		makeReshaped();
		const size_t count = mMeshTable.size();
		if (!mTable || count > mTableCapacity) {
			// Made again larger, whole.
			if (mTable) {
				mTablesLeft.push_back(mTable);
			}
			mTableCapacity = tableCapacity(count);
			mTable = rhi->createBuffer(tableDesc(mTableCapacity));
			rhi->updateBuffer(mTable, 0, count * sizeof(GpuMesh), mMeshTable.data());
		}
		else {
			// The entries added since, and those changed, as runs that touch or overlap made one.
			if (count > mTableSent) {
				mChanged.emplace_back(static_cast<uint32_t>(mTableSent), static_cast<uint32_t>(count - mTableSent));
			}
			std::sort(mChanged.begin(), mChanged.end());
			for (size_t i = 0; i < mChanged.size();) {
				const size_t first = mChanged[i].first;
				size_t end = first + mChanged[i].second;
				for (++i; i < mChanged.size() && mChanged[i].first <= end; ++i) {
					end = (std::max)(end, size_t{ mChanged[i].first } + mChanged[i].second);
				}
				end = (std::min)(end, count);
				if (end > first) {
					rhi->updateBuffer(mTable, first * sizeof(GpuMesh), (end - first) * sizeof(GpuMesh), mMeshTable.data() + first);
				}
			}
		}
		mTableSent = count;
		mChanged.clear();
		seal();
		return mTable;
	}

	void MeshVaoRegistry::seal() {
		mPool.seal();
		mSealedCount = mMeshTable.size();
		mDrawnBefore.clear();
		mDrawnSorted = true;
		if (mDrawn) {
			std::vector<GpuMesh>().swap(mDrawnTable);
			mDrawn = false;
		}
	}

	void MeshVaoRegistry::prepare(const MeshPool::Remake& remake) {
		SFE_PROFILE_ZONE("Mesh table laid out");
		// The chains' levels held and the table do not change while the pool is laid again: no change is made or begun, no
		// mesh is put up (streamFrame, initMeshes). What does change -- the need, the holds -- is not read here.
		const size_t count = mMeshTable.size();
		mLaidTableCapacity = tableCapacity(count);
		mLaidTable.reserve(mLaidTableCapacity);
		mLaidTable.assign(mMeshTable.begin(), mMeshTable.end());
		for (const auto& chain : mStreamed) {
			if (chain.held < chain.levels) {
				entriesOf(chain, remake.places[chain.piece], &mLaidTable[chain.meshId]);
			}
		}
		// Made with its contents, the whole of its length.
		mLaidTable.resize(mLaidTableCapacity);
		mLaidTableBuffer = Engine::instance()->rhi()->createBuffer(tableDesc(mLaidTableCapacity), mLaidTable.data());
		mLaidTable.resize(count);
	}

	void MeshVaoRegistry::put(const MeshPool::Remake&) {
		// The frame's table kept as it was, while the frame is drawn (drawnEntry): the first laid again since it was taken.
		if (!mDrawn) {
			mDrawnTable = std::move(mMeshTable);
			mDrawn = true;
		}
		mMeshTable = std::move(mLaidTable);
		mLaidTable = {};
		// On the device as well, all of it: nothing is left to send.
		if (mTable) {
			mTablesLeft.push_back(mTable);
		}
		mTable = mLaidTableBuffer;
		mLaidTableBuffer = {};
		mTableCapacity = mLaidTableCapacity;
		mTableSent = mMeshTable.size();
		mChanged.clear();
	}

	GpuMesh MeshVaoRegistry::drawnEntry(const size_t id) {
		std::lock_guard lock(mMutex);
		if (id >= mSealedCount) {
			return {};
		}
		// The first kept of an entry is as it went up: kept in order, found by its id once sorted, those alike in order.
		if (!mDrawnSorted) {
			std::stable_sort(mDrawnBefore.begin(), mDrawnBefore.end(), [](const auto& a, const auto& b) { return a.first < b.first; });
			mDrawnSorted = true;
		}
		const auto before = std::lower_bound(mDrawnBefore.begin(), mDrawnBefore.end(), static_cast<uint32_t>(id),
			[](const auto& one, const uint32_t key) { return one.first < key; });
		if (before != mDrawnBefore.end() && before->first == id) {
			return before->second;
		}
		return mDrawn ? mDrawnTable[id] : mMeshTable[id];
	}

	void MeshVaoRegistry::hold(const uint32_t meshId, const uint32_t level, const int add) {
		std::lock_guard lock(mMutex);
		const auto it = mStreamedOf.find(meshId);
		if (it == mStreamedOf.end()) {
			return;
		}
		auto& chain = mStreamed[it->second];
		auto& count = chain.holds[(std::min)(level, chain.levels - 1)];
		count = add < 0 ? (count > 0 ? count - 1 : 0) : count + 1;
	}

	bool MeshVaoRegistry::holds(const uint32_t meshId, const uint32_t level) {
		std::lock_guard lock(mMutex);
		const auto it = mStreamedOf.find(meshId);
		if (it == mStreamedOf.end()) {
			return true;
		}
		const auto& chain = mStreamed[it->second];
		return chain.held <= level && chain.heldSince < mPool.frame();
	}

	MeshVaoRegistry::StreamStatus MeshVaoRegistry::streamStatus() {
		std::lock_guard lock(mMutex);
		const auto pool = mPool.status();
		StreamStatus status;
		status.capacityBytes = pool.capacityBytes;
		status.plannedBytes = pool.plannedBytes;
		status.wholeBytes = pool.wholeBytes;
		status.retiredBytes = pool.retiredBytes;
		status.freeBytes = pool.freeBytes;
		status.largestFreeBytes = pool.largestFreeBytes;
		status.freePieces = pool.freePieces;
		status.remaking = pool.remaking;
		status.sentBytes = pool.sentBytes;
		status.movedBytes = pool.movedBytes;
		status.resized = pool.resized;
		status.clearings = pool.clearings;
		for (const auto& chain : mStreamed) {
			if (chain.held >= chain.levels) {
				++status.bare;
				continue;
			}
			const uint32_t coarsest = chain.levels - 1;
			const uint64_t root = chain.prefix[coarsest] * kVertexBytes + uint64_t{ chain.indices[coarsest] } * kIndexBytes;
			status.rootBytes += root;
			status.streamedBytes += chain.prefix[chain.held] * kVertexBytes + uint64_t{ chain.pieceIndices(chain.held) } * kIndexBytes - root;
			++status.byHeld[(std::min)(chain.held, MeshStreaming::kMostLevels - 1)];
		}
		for (const auto& change : mWork.onTheirWay()) {
			status.streamedBytes += change->bytes;
		}
		status.chains = mStreamed.size();
		for (const auto& [id, asked] : mChanges) {
			const auto it = mStreamedOf.find(id);
			if (it == mStreamedOf.end()) {
				continue;
			}
			const auto& chain = mStreamed[it->second];
			const uint32_t now = chain.busy ? chain.going : chain.held;
			const uint32_t level = (std::min)(asked, chain.levels);
			if (level != now) {
				++status.changesLeft;
				status.finerLeft += level < now ? 1 : 0;
			}
		}
		status.onTheirWay = mWork.onTheirWay().size();
		return status;
	}

	template <typename Element>
	void MeshVaoRegistry::sendList(const ClusterList list, const std::vector<Element>& all, const size_t first) {
		static const char* const names[kClusterLists] = { "MeshVaoRegistry clusters", "MeshVaoRegistry cluster nodes",
			"MeshVaoRegistry cluster vertices", "MeshVaoRegistry cluster triangles", "MeshVaoRegistry cluster skins", "MeshVaoRegistry skins" };
		if (all.empty()) {
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		auto& buffer = mClusterBuffers[list];
		if (buffer && all.size() <= mClusterCapacity[list]) {
			if (all.size() > first) {
				rhi->updateBuffer(buffer, first * sizeof(Element), (all.size() - first) * sizeof(Element), all.data() + first);
			}
			return;
		}
		if (buffer) {
			// Frames already recorded may still read it; the RHI keeps it until they have finished.
			rhi->destroyBuffer(buffer);
		}
		mClusterCapacity[list] = (std::max)(all.size() + all.size() / 4, size_t{ 1024 });
		Render::BufferDesc desc;
		desc.usage = Render::BufferUsage::Storage;
		desc.cpuAccess = Render::CpuAccess::None;
		desc.size = mClusterCapacity[list] * sizeof(Element);
		desc.debugName = names[list];
		desc.always = list == kVertexSkins ? "how the vertices of every mesh hang from its bones" : "the clusters of every mesh drawn by them";
		buffer = rhi->createBuffer(desc);
		rhi->updateBuffer(buffer, 0, all.size() * sizeof(Element), all.data());
	}

	void MeshVaoRegistry::addSkins(const Mesh<Vertex3D>& mesh) {
		const size_t first = mVertexSkins.all().size();
		mVertexSkins.add(mesh.vertices.read().data(), mesh.vertices.size());
		if (mVertexSkins.all().size() > first) {
			sendList(kVertexSkins, mVertexSkins.all(), first);
		}
	}

	void MeshVaoRegistry::addClusters(const Mesh<Vertex3D>& mesh, RenderMeshData& data, GpuMesh& entry) {
		// A mesh the registry skins and its clusters do not, or the other way round (bones named, none weighed), is drawn
		// whole: the walk places a skinned mesh's clusters by the bones they name.
		if (!mesh.clusters || !*mesh.clusters || data.skinned != mesh.clusters->skinned) {
			return;
		}
		auto part = clusterPoolPart(*mesh.clusters, data.meshId, static_cast<uint32_t>(mClusters.size()), static_cast<uint32_t>(mClusterNodes.size()),
			static_cast<uint32_t>(mClusterVertices.size()), static_cast<uint32_t>(mClusterTriangles.size()), static_cast<uint32_t>(mClusterSkins.size()),
			data.firstVertex, mesh.detail * (std::max)({ entry.boundsMax[0] - entry.boundsMin[0], entry.boundsMax[1] - entry.boundsMin[1],
				entry.boundsMax[2] - entry.boundsMin[2] }));
		if (part.widestTier > kClusterTier) {
			LogsModule::Logger::LOG_WARNING("MeshVaoRegistry: a mesh's clusters' walk holds %u nodes in a tier, past the cluster pass's %u: drawn whole",
				part.widestTier, kClusterTier);
			return;
		}
		const auto put = [&](const ClusterList list, auto& all, const auto& added) {
			const size_t first = all.size();
			all.insert(all.end(), added.begin(), added.end());
			sendList(list, all, first);
		};
		entry.clusterRoot = static_cast<uint32_t>(mClusterNodes.size());
		put(kClusterRecords, mClusters, part.clusters);
		put(kClusterNodes, mClusterNodes, part.nodes);
		put(kClusterVertices, mClusterVertices, part.vertices);
		put(kClusterTriangles, mClusterTriangles, part.triangles);
		put(kClusterSkins, mClusterSkins, part.skins);
		entry.clusterSkin = part.clusterSkin;
		data.clustered = true;
	}

	MeshVaoRegistry::ClusterBuffers MeshVaoRegistry::clusterBuffers() {
		std::lock_guard lock(mMutex);
		// Made empty before any mesh has clusters: a set of the cluster pass's, or a clustered shader's, is written whole.
		for (size_t list = 0; list < kClusterLists; ++list) {
			if (!mClusterBuffers[list]) {
				Render::BufferDesc desc;
				desc.usage = Render::BufferUsage::Storage;
				desc.cpuAccess = Render::CpuAccess::None;
				desc.size = 1024;
				desc.debugName = "MeshVaoRegistry clusters (none yet)";
				mClusterBuffers[list] = Engine::instance()->rhi()->createBuffer(desc);
				mClusterCapacity[list] = 0;
			}
		}
		return { mClusterBuffers[kClusterRecords], mClusterBuffers[kClusterNodes], mClusterBuffers[kClusterVertices],
			mClusterBuffers[kClusterTriangles], mClusterBuffers[kClusterSkins], mClusterBuffers[kVertexSkins] };
	}

	void MeshVaoRegistry::addPullBindings(Render::DescriptorSetLayoutDesc& layout) {
		for (const uint32_t binding : kPullBindings) {
			layout.bindings.emplace_back(binding, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
		}
	}

	void MeshVaoRegistry::bindPull(Render::RenderHardwareInterface& rhi, const Render::DescriptorSetHandle set) {
		const auto lists = clusterBuffers();
		const auto vertices = lists.vertices;
		const auto& bound = mPool.boundStreams();
		const auto places = bound[VertexStreams::kPlace];
		const auto surfaces = bound[VertexStreams::kSurface];
		const auto skins = lists.vertexSkins;
		if (!set || !vertices || !places || !surfaces || !skins) {
			return;
		}
		const std::array<uint32_t, 4> ids = { vertices.id, places.id, surfaces.id, skins.id };
		{
			std::lock_guard lock(mPullMutex);
			const auto [bound, fresh] = mPullBound.try_emplace(set.id, ids);
			if (!fresh && bound->second == ids) {
				return;
			}
			bound->second = ids;
		}
		rhi.updateDescriptorSets({
			{ .set = set, .binding = kPullBindings[0], .buffers{ { vertices } } },
			{ .set = set, .binding = kPullBindings[1], .buffers{ { places } } },
			{ .set = set, .binding = kPullBindings[2], .buffers{ { surfaces } } },
			{ .set = set, .binding = kPullBindings[3], .buffers{ { skins } } },
		});
	}

	std::vector<GpuMesh> MeshVaoRegistry::meshTable(const size_t first, const size_t count) {
		std::lock_guard lock(mMutex);
		if (first >= mMeshTable.size()) {
			return {};
		}
		const size_t end = count >= mMeshTable.size() - first ? mMeshTable.size() : first + count;
		return { mMeshTable.begin() + static_cast<std::ptrdiff_t>(first), mMeshTable.begin() + static_cast<std::ptrdiff_t>(end) };
	}

	GpuMesh MeshVaoRegistry::meshEntry(const size_t id) {
		std::lock_guard lock(mMutex);
		return id < mMeshTable.size() ? mMeshTable[id] : GpuMesh{};
	}

	size_t MeshVaoRegistry::meshCount() {
		std::lock_guard lock(mMutex);
		return mMeshTable.size();
	}

	void MeshVaoRegistry::bindVertexBuffers(const Render::CommandListHandle cmd) const {
		auto* rhi = Engine::instance()->rhi();
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			rhi->cmdBindVertexBuffer(cmd, stream, mPool.boundStreams()[stream], 0);
		}
	}
}
