#include "MeshVaoRegistry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>

#include "ClusterMesh.h"
#include "MeshStreaming.h"

#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceThread.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE {
	namespace {
		constexpr size_t kInitialVertices = 1u << 18;
		constexpr size_t kInitialIndices = 1u << 20;
		// How much past half as much again as it is to hold the pieces' region is before it is laid again smaller: 4.5 MiB
		// of vertices, 1 MiB of indices.
		constexpr size_t kShrinkVertices = 1u << 16;
		constexpr size_t kShrinkIndices = 1u << 18;

		// The metres one unit of the mesh's first UV spans on it: the root of its triangles' area over their UVs' area,
		// each summed over the mesh. 0 where its UVs cover nothing.
		float uvMetres(const Mesh<Vertex3D>& mesh) {
			double world = 0.0;
			double uv = 0.0;
			const auto& v = mesh.vertices;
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

		// A chain's level's indices: the full mesh's, or a coarser level's.
		const std::vector<uint32_t>& levelIndices(const Mesh<Vertex3D>& mesh, const uint32_t level) {
			return level == 0 ? mesh.indices : mesh.lodIndices[level - 1];
		}

		// Its vertices in level order (MeshStreaming::levelOrder).
		MeshStreaming::LevelOrder levelOrderOf(const Mesh<Vertex3D>& mesh) {
			std::vector<const std::vector<uint32_t>*> levels{ &mesh.indices };
			for (const auto& level : mesh.lodIndices) {
				levels.push_back(&level);
			}
			return MeshStreaming::levelOrder(levels, mesh.vertices.size());
		}

		void sphereOf(const ClusterSphere& sphere, float (&out)[4]) {
			out[0] = sphere.centre[0];
			out[1] = sphere.centre[1];
			out[2] = sphere.centre[2];
			out[3] = sphere.radius;
		}
	}

	ClusterPoolPart clusterPoolPart(const ClusterMesh& clusters, const uint32_t meshId, const uint32_t firstCluster, const uint32_t firstNode,
		const uint32_t firstVertex, const uint32_t firstTriangle, const uint32_t firstSkin, const uint32_t vertexBase) {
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
			GpuCluster record;
			sphereOf(cluster.bounds, record.bounds);
			for (int a = 0; a < 3; ++a) {
				record.cone[a] = cluster.coneAxis[a];
			}
			record.cone[3] = cluster.coneCutoff;
			// The mesh as it is errs by nothing; a root is replaced by nothing (ClusterSelect's clusterGroupPixels).
			if (cluster.self != ClusterMesh::kNoGroup) {
				sphereOf(clusters.groups[cluster.self].lodBounds, record.lodSelf);
				record.selfError = clusters.groups[cluster.self].error;
				record.selfLost = clusters.groups[cluster.self].lost;
			}
			else {
				sphereOf(cluster.bounds, record.lodSelf);
			}
			if (cluster.parent != ClusterMesh::kNoGroup) {
				sphereOf(clusters.groups[cluster.parent].lodBounds, record.lodParent);
				record.parentError = clusters.groups[cluster.parent].error;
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
			GpuClusterNode record;
			sphereOf(node.bounds, record.bounds);
			sphereOf(node.lodBounds, record.lodBounds);
			record.parentError = node.parentError;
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
		// The shared buffers are written on the device's thread only (Render::DeviceThread): the upload queue and a grow
		// both touch state the frame being recorded reads.
		if (Render::DeviceThread::here()) {
			initMeshes({ mesh });
		}
		else {
			// Queued before the workers stop, it is run before they are gone; once they stop, none is queued.
			Render::DeviceThread::run([mesh]() {
				MeshVaoRegistry::instance()->initMesh(mesh);
			}, "Mesh upload");
		}
		std::lock_guard lock(mMutex);
		return mMeshVAO[mesh];
	}

	void MeshVaoRegistry::initMeshes(const std::vector<Mesh<Vertex3D>*>& meshes) {
		if (!Render::DeviceThread::here()) {
			Render::DeviceThread::run([&meshes]() {
				MeshVaoRegistry::instance()->initMeshes(meshes);
			}, "Mesh upload");
			return;
		}
		std::unique_lock lock(mMutex);
		// The meshes not uploaded yet, back to back in one range of each buffer: the buffers grow once for all of them, and
		// their vertices and indices go up as one copy each. Uploaded one by one, a terrain's thousand chunks took seconds.
		std::vector<Mesh<Vertex3D>*> pending;
		size_t vertexCount = 0;
		size_t indexCount = 0;
		for (auto* mesh : meshes) {
			const auto& data = mMeshVAO[mesh];
			if (data.meshId != 0 || (mesh->vertices.empty() && mesh->indices.empty())
				|| std::find(pending.begin(), pending.end(), mesh) != pending.end()) {
				continue;
			}
			pending.push_back(mesh);
			const auto [vertices, indices] = roomAtLoad(*mesh);
			vertexCount += vertices;
			indexCount += indices;
		}
		if (pending.empty()) {
			return;
		}
		uint32_t firstVertex = 0;
		uint32_t firstIndex = 0;
		// Offsets are uint32 in RenderMeshData, the mesh table and the draw commands. Past that the meshes are left
		// unuploaded (meshId 0, never drawn) instead of wrapping onto the start of the buffers.
		if (!takeFixed(vertexCount, indexCount, firstVertex, firstIndex, true)) {
			LogsModule::Logger::LOG_ERROR("MeshVaoRegistry: shared buffers are full (%zu vertices, %zu indices more), meshes not uploaded",
				vertexCount, indexCount);
			return;
		}
		std::vector<Vertex3D> vertices;
		std::vector<uint32_t> indices;
		vertices.reserve(vertexCount);
		indices.reserve(indexCount);
		for (auto* mesh : pending) {
			place(mesh, mMeshVAO[mesh], firstVertex + static_cast<uint32_t>(vertices.size()), firstIndex + static_cast<uint32_t>(indices.size()),
				vertices, indices);
		}
		writeVertices(firstVertex, vertices.data(), vertices.size());
		if (!indices.empty()) {
			Engine::instance()->rhi()->updateBuffer(mIndexBuffer, static_cast<size_t>(firstIndex) * sizeof(uint32_t), indices.size() * sizeof(uint32_t),
				indices.data());
		}
	}

	void MeshVaoRegistry::reserve(const size_t vertices, const size_t indices) {
		if (!Render::DeviceThread::here()) {
			Render::DeviceThread::run([vertices, indices] { MeshVaoRegistry::instance()->reserve(vertices, indices); }, "Mesh room");
			return;
		}
		std::unique_lock lock(mMutex);
		// The region of what is put up for good made that much larger at once where it has not the room: what is about to
		// be put up is known, none to spare.
		uint32_t vertex = 0;
		uint32_t index = 0;
		takeFixed(vertices, indices, vertex, index, false);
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

	bool MeshVaoRegistry::takeFixed(const size_t vertices, const size_t indices, uint32_t& vertex, uint32_t& index, const bool spare) {
		const uint64_t needVertices = mFixedVertices + vertices;
		const uint64_t needIndices = mFixedIndices + indices;
		if (!mStreams[0] || needVertices > mFixedRoomVertices || needIndices > mFixedRoomIndices) {
			// A quarter to spare where models are put up a few at a time: each laying again moves it all.
			const auto grown = [spare](const uint64_t need, const size_t room, const size_t least) -> uint64_t {
				return need <= room ? room : (std::max)(spare ? need + need / 4 : need, uint64_t{ least });
			};
			const uint64_t fixedVertices = grown(needVertices, mFixedRoomVertices, kInitialVertices);
			const uint64_t fixedIndices = grown(needIndices, mFixedRoomIndices, kInitialIndices);
			if (fixedVertices + mPieceRoomVertices > UINT32_MAX || fixedIndices + mPieceRoomIndices > UINT32_MAX) {
				return false;
			}
			relayout(fixedVertices, fixedIndices, mPieceRoomVertices, mPieceRoomIndices);
		}
		vertex = static_cast<uint32_t>(mFixedVertices);
		index = static_cast<uint32_t>(mFixedIndices);
		return true;
	}

	bool MeshVaoRegistry::takePiece(const size_t vertices, const size_t indices, uint32_t& vertex, uint32_t& index) {
		const auto tryTake = [&] {
			const uint64_t takenVertex = mFreeVertices.take(vertices);
			const uint64_t takenIndex = mFreeIndices.take(indices);
			if (takenVertex == MeshStreaming::FreeRanges::kNone || takenIndex == MeshStreaming::FreeRanges::kNone) {
				if (takenVertex != MeshStreaming::FreeRanges::kNone) {
					mFreeVertices.give(takenVertex, vertices);
				}
				if (takenIndex != MeshStreaming::FreeRanges::kNone) {
					mFreeIndices.give(takenIndex, indices);
				}
				return false;
			}
			vertex = static_cast<uint32_t>(takenVertex);
			index = static_cast<uint32_t>(takenIndex);
			return true;
		};
		if (mStreams[0] && tryTake()) {
			mPieceWaitSince = 0;
			return true;
		}
		// What was let go of is given back once the frames in flight then are done: waited for while it and the free room
		// would hold the ask, as long as that takes at most -- it may come back in pieces too short still.
		if (mStreams[0] && !mRetired.empty()) {
			uint64_t retiredVertices = 0;
			uint64_t retiredIndices = 0;
			for (const auto& piece : mRetired) {
				retiredVertices += piece.vertices;
				retiredIndices += piece.indices;
			}
			if (mFreeVertices.free() + retiredVertices >= vertices && mFreeIndices.free() + retiredIndices >= indices) {
				if (mPieceWaitSince == 0) {
					mPieceWaitSince = mFrame;
				}
				if (mFrame - mPieceWaitSince <= static_cast<uint64_t>(mFramesInFlight) + 1) {
					return false;
				}
			}
		}
		mPieceWaitSince = 0;
		// None free that long: laid again, the pieces packed -- what was let go of left behind -- and their region as large as
		// the plan and this ask, never smaller here than it is (it is made smaller in streamFrame).
		const auto [roomVertices, roomIndices] = pieceRoom(vertices, indices);
		const uint64_t pieceVertices = (std::max)(roomVertices, mPieceRoomVertices);
		const uint64_t pieceIndices = (std::max)(roomIndices, mPieceRoomIndices);
		if (mFixedRoomVertices + pieceVertices > UINT32_MAX || mFixedRoomIndices + pieceIndices > UINT32_MAX) {
			return false;
		}
		relayout(mFixedRoomVertices, mFixedRoomIndices, pieceVertices, pieceIndices);
		return tryTake();
	}

	std::pair<size_t, size_t> MeshVaoRegistry::pieceRoom(const size_t vertices, const size_t indices) const {
		const uint64_t wantVertices = (std::max)(mPlannedVertices, mPieceVertices + vertices);
		const uint64_t wantIndices = (std::max)(mPlannedIndices, mPieceIndices + indices);
		return { wantVertices + wantVertices / 8, wantIndices + wantIndices / 8 };
	}

	void MeshVaoRegistry::relayout(const size_t fixedVertices, const size_t fixedIndices, const size_t pieceVertices, const size_t pieceIndices) {
		auto* rhi = Engine::instance()->rhi();
		Move move;
		const bool moving = static_cast<bool>(mStreams[0]);
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			move.fromStreams[stream] = mStreams[stream];
		}
		move.fromIndices = mIndexBuffer;

		const size_t vertexCapacity = (std::max)(fixedVertices + pieceVertices, size_t{ 1 });
		const size_t indexCapacity = (std::max)(fixedIndices + pieceIndices, size_t{ 1 });
		const size_t strides[VertexStreams::kCount] = { sizeof(VertexStreams::Place), sizeof(VertexStreams::Surface), sizeof(VertexStreams::Skin) };
		const char* names[VertexStreams::kCount] = { "MeshVaoRegistry places", "MeshVaoRegistry surfaces", "MeshVaoRegistry skins" };
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			Render::BufferDesc vboDesc;
			// Read as words too, by a clustered group's vertex shader (sfe_vertex_input.glsl).
			vboDesc.usage = Render::BufferUsage::Vertex | Render::BufferUsage::Storage;
			vboDesc.cpuAccess = Render::CpuAccess::None;
			vboDesc.size = vertexCapacity * strides[stream];
			vboDesc.debugName = names[stream];
			mStreams[stream] = rhi->createBuffer(vboDesc);
			move.toStreams[stream] = mStreams[stream];
		}
		Render::BufferDesc eboDesc;
		eboDesc.usage = Render::BufferUsage::Index;
		eboDesc.cpuAccess = Render::CpuAccess::None;
		eboDesc.size = indexCapacity * sizeof(unsigned int);
		eboDesc.debugName = "MeshVaoRegistry shared EBO";
		mIndexBuffer = rhi->createBuffer(eboDesc);
		move.toIndices = mIndexBuffer;

		// What is put up for good where it was; the pieces held packed after their region's start, in the order they lie, so
		// neighbours move as one run.
		std::vector<Streamed*> holding;
		std::vector<uint64_t> vertexAt;
		std::vector<uint64_t> vertexCounts;
		std::vector<uint64_t> indexAt;
		std::vector<uint64_t> indexCounts;
		for (auto& chain : mStreamed) {
			if (chain.held + 1 < chain.levels) {
				holding.push_back(&chain);
				vertexAt.push_back(chain.pieceVertex);
				vertexCounts.push_back(chain.prefix[chain.held]);
				indexAt.push_back(chain.pieceIndex);
				indexCounts.push_back(chain.pieceIndices(chain.held));
			}
		}
		if (mFixedVertices > 0) {
			move.vertices.push_back({ 0, 0, mFixedVertices });
		}
		if (mFixedIndices > 0) {
			move.indices.push_back({ 0, 0, mFixedIndices });
		}
		const auto vertexRuns = MeshStreaming::pack(vertexAt, vertexCounts, fixedVertices);
		const auto indexRuns = MeshStreaming::pack(indexAt, indexCounts, fixedIndices);
		move.vertices.insert(move.vertices.end(), vertexRuns.begin(), vertexRuns.end());
		move.indices.insert(move.indices.end(), indexRuns.begin(), indexRuns.end());
		uint64_t vertex = fixedVertices;
		uint64_t index = fixedIndices;
		for (size_t i = 0; i < holding.size(); ++i) {
			holding[i]->pieceVertex = static_cast<uint32_t>(vertexAt[i]);
			holding[i]->pieceIndex = static_cast<uint32_t>(indexAt[i]);
			vertex += vertexCounts[i];
			index += indexCounts[i];
			writeEntries(*holding[i]);
		}
		// What was let go of stays in the old buffers, for the frames recorded before that read it.
		mRetired.clear();
		mFreeVertices = {};
		mFreeIndices = {};
		mFreeVertices.give(vertex, fixedVertices + pieceVertices - vertex);
		mFreeIndices.give(index, fixedIndices + pieceIndices - index);
		mFixedRoomVertices = fixedVertices;
		mFixedRoomIndices = fixedIndices;
		mPieceRoomVertices = pieceVertices;
		mPieceRoomIndices = pieceIndices;
		mPieceWaitSince = 0;
		++mRelaid;
		if (moving) {
			for (const auto buffer : move.fromStreams) {
				mMovedFrom.push_back(buffer);
			}
			mMovedFrom.push_back(move.fromIndices);
			mMoves.push_back(std::move(move));
		}
		else {
			// Nothing to move: drawn from at once.
			std::copy(std::begin(mStreams), std::end(mStreams), mBoundStreams.begin());
			mBoundIndices = mIndexBuffer;
		}
	}

	void MeshVaoRegistry::recordMoves(const Render::CommandListHandle cmd) {
		std::vector<Move> moves;
		std::vector<Render::BufferHandle> from;
		{
			std::lock_guard lock(mMutex);
			moves.swap(mMoves);
			from.swap(mMovedFrom);
			// Drawn from by what is recorded after the moves.
			std::copy(std::begin(mStreams), std::end(mStreams), mBoundStreams.begin());
			mBoundIndices = mIndexBuffer;
		}
		auto* rhi = Engine::instance()->rhi();
		for (const auto buffer : mCopiedFrom) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		mCopiedFrom = std::move(from);
		if (moves.empty()) {
			return;
		}
		using Render::AccessMask;
		using Render::PipelineStage;
		const size_t strides[VertexStreams::kCount] = { sizeof(VertexStreams::Place), sizeof(VertexStreams::Surface), sizeof(VertexStreams::Skin) };
		// In the order they were laid: a second laying before a frame moves from what the first moved into.
		for (const auto& move : moves) {
			// After what the uploads and the moves before wrote.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Transfer, AccessMask::TransferWrite, AccessMask::TransferRead });
			for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
				for (const auto& run : move.vertices) {
					rhi->cmdCopyBuffer(cmd, move.fromStreams[stream], move.toStreams[stream], run.from * strides[stream], run.to * strides[stream],
						run.count * strides[stream]);
				}
			}
			for (const auto& run : move.indices) {
				rhi->cmdCopyBuffer(cmd, move.fromIndices, move.toIndices, run.from * sizeof(uint32_t), run.to * sizeof(uint32_t),
					run.count * sizeof(uint32_t));
			}
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer,
			PipelineStage::VertexInput | PipelineStage::VertexShader | PipelineStage::FragmentShader | PipelineStage::Compute,
			AccessMask::TransferWrite, AccessMask::VertexAttributeRead | AccessMask::IndexRead | AccessMask::ShaderRead });
	}

	void MeshVaoRegistry::place(Mesh<Vertex3D>* mesh, RenderMeshData& data, const uint32_t vertex, const uint32_t index,
		std::vector<Vertex3D>& vertices, std::vector<uint32_t>& indices) {
		data.meshId = mNextMeshId++;
		data.firstVertex = vertex;
		data.firstIndex = index;
		data.vertexCount = static_cast<uint32_t>(mesh->vertices.size());
		data.indexCount = static_cast<uint32_t>(mesh->indices.size());
		data.lodCount = 1u + static_cast<uint32_t>(mesh->lodIndices.size());
		data.oneSided = mesh->oneSided;
		// The loader fills a vertex's bones from the first slot on (a rigid part under a bone takes the first alone).
		data.skinned = std::any_of(mesh->vertices.begin(), mesh->vertices.end(), [](const Vertex3D& v) { return v.boneIDs[0] >= 0; });

		GpuMesh entry;
		entry.firstIndex = data.firstIndex;
		entry.indexCount = data.indexCount;
		entry.firstVertex = data.firstVertex;
		entry.vertexCount = data.vertexCount;
		if (!mesh->vertices.empty()) {
			for (int i = 0; i < 3; ++i) {
				entry.boundsMin[i] = entry.boundsMax[i] = mesh->vertices.front().position[i];
			}
			for (const auto& v : mesh->vertices) {
				for (int i = 0; i < 3; ++i) {
					entry.boundsMin[i] = (std::min)(entry.boundsMin[i], v.position[i]);
					entry.boundsMax[i] = (std::max)(entry.boundsMax[i], v.position[i]);
				}
				if (v.boneIDs[0] >= 0) {
					entry.skinned = mesh->poseBounds ? 1 + mesh->poseBounds : 1;
				}
			}
		}
		entry.lodCount = data.lodCount;
		entry.uvMetres = uvMetres(*mesh);
		for (size_t level = 0; level < mesh->lodErrors.size() && level < GpuMesh::kMaxLodErrors; ++level) {
			entry.lodErrors[level] = mesh->lodErrors[level];
		}
		for (size_t level = 0; level < mesh->lodLost.size() && level < GpuMesh::kMaxLodErrors; ++level) {
			entry.lodLost[level] = mesh->lodLost[level];
		}

		if (!streamed(*mesh)) {
			vertices.insert(vertices.end(), mesh->vertices.begin(), mesh->vertices.end());
			indices.insert(indices.end(), mesh->indices.begin(), mesh->indices.end());
			for (const auto& level : mesh->lodIndices) {
				indices.insert(indices.end(), level.begin(), level.end());
			}
			mFixedVertices += mesh->vertices.size();
			mFixedIndices += roomAtLoad(*mesh).second;
			addClusters(*mesh, data, entry);
			mMeshTable.push_back(entry);
			// One id per level, consecutive, so a caller holding the full detail id reaches the rest by adding to
			// it. Bounds and skinning are the mesh's own and do not change with the level.
			uint32_t levelFirstIndex = data.firstIndex + data.indexCount;
			for (size_t level = 0; level < mesh->lodIndices.size(); ++level) {
				GpuMesh coarse = entry;
				// A coarser level is drawn whole: its mesh's clusters are the first level's.
				coarse.clusterRoot = GpuMesh::kNoClusters;
				coarse.firstIndex = levelFirstIndex;
				coarse.indexCount = static_cast<uint32_t>(mesh->lodIndices[level].size());
				coarse.lodIndex = static_cast<uint32_t>(level) + 1u;
				levelFirstIndex += coarse.indexCount;
				mMeshTable.push_back(coarse);
				++mNextMeshId;
			}
			return;
		}

		// Streamed: its coarsest level here, for good, in level order; the finer ones as the plan asks (streamFrame).
		Streamed chain;
		chain.mesh = mesh;
		chain.meshId = data.meshId;
		chain.levels = data.lodCount;
		const auto order = levelOrderOf(*mesh);
		for (uint32_t level = 0; level < chain.levels; ++level) {
			chain.prefix[level] = order.prefix[level];
			chain.indices[level] = static_cast<uint32_t>(levelIndices(*mesh, level).size());
		}
		const uint32_t coarsest = chain.levels - 1;
		chain.homeVertex = vertex;
		chain.homeIndex = index;
		chain.held = coarsest;
		chain.heldSince = mFrame;
		for (uint32_t place = 0; place < chain.prefix[coarsest]; ++place) {
			vertices.push_back(mesh->vertices[order.vertices[place]]);
		}
		MeshStreaming::remap(order, levelIndices(*mesh, coarsest), indices);
		mFixedVertices += chain.prefix[coarsest];
		mFixedIndices += chain.indices[coarsest];
		for (uint32_t level = 0; level < chain.levels; ++level) {
			GpuMesh one = entry;
			one.indexCount = chain.indices[level];
			one.lodIndex = level;
			mMeshTable.push_back(one);
		}
		mNextMeshId += coarsest;
		mStreamedOf[chain.meshId] = static_cast<uint32_t>(mStreamed.size());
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
		for (uint32_t l = level; l + 1 < levels; ++l) {
			count += indices[l];
		}
		return count;
	}

	void MeshVaoRegistry::pieceOf(const Streamed& chain, const uint32_t level, std::vector<Vertex3D>& vertices, std::vector<uint32_t>& indices) const {
		const auto order = levelOrderOf(*chain.mesh);
		for (uint32_t place = 0; place < chain.prefix[level]; ++place) {
			vertices.push_back(chain.mesh->vertices[order.vertices[place]]);
		}
		// The coarsest of its levels first: one let go of from the finest end leaves the rest where they are.
		for (uint32_t l = chain.levels - 1; l-- > level;) {
			MeshStreaming::remap(order, levelIndices(*chain.mesh, l), indices);
		}
	}

	void MeshVaoRegistry::writeEntries(const Streamed& chain) {
		const uint32_t coarsest = chain.levels - 1;
		for (uint32_t level = 0; level < chain.levels; ++level) {
			auto& entry = mMeshTable[chain.meshId + level];
			entry.lodHeld = chain.held;
			entry.vertexCount = chain.prefix[level];
			if (level >= chain.held && level < coarsest) {
				entry.firstVertex = chain.pieceVertex;
				entry.firstIndex = chain.pieceIndex + chain.pieceIndices(level + 1);
			}
			else {
				// The coarsest, and a level not held, which no copy is drawn at (lodHeld): where the coarsest lies.
				entry.firstVertex = chain.homeVertex;
				entry.firstIndex = chain.homeIndex;
			}
		}
		mChanged.emplace_back(chain.meshId, chain.levels);
	}

	bool MeshVaoRegistry::refine(Streamed& chain, const uint32_t level) {
		const uint32_t vertexCount = chain.prefix[level];
		const uint32_t indexCount = chain.pieceIndices(level);
		uint32_t vertex = 0;
		uint32_t index = 0;
		if (!takePiece(vertexCount, indexCount, vertex, index)) {
			return false;
		}
		std::vector<Vertex3D> vertices;
		std::vector<uint32_t> indices;
		vertices.reserve(vertexCount);
		indices.reserve(indexCount);
		pieceOf(chain, level, vertices, indices);
		writeVertices(vertex, vertices.data(), vertices.size());
		if (!indices.empty()) {
			Engine::instance()->rhi()->updateBuffer(mIndexBuffer, static_cast<size_t>(index) * sizeof(uint32_t), indices.size() * sizeof(uint32_t),
				indices.data());
		}
		if (chain.held + 1 < chain.levels) {
			retire(chain.pieceVertex, chain.prefix[chain.held], chain.pieceIndex, chain.pieceIndices(chain.held));
		}
		mPieceVertices += vertexCount;
		mPieceIndices += indexCount;
		chain.pieceVertex = vertex;
		chain.pieceIndex = index;
		chain.held = level;
		chain.heldSince = mFrame;
		writeEntries(chain);
		return true;
	}

	void MeshVaoRegistry::coarsen(Streamed& chain, const uint32_t level) {
		const uint32_t from = chain.held;
		const uint32_t to = (std::min)(level, chain.levels - 1);
		if (to + 1 >= chain.levels) {
			retire(chain.pieceVertex, chain.prefix[from], chain.pieceIndex, chain.pieceIndices(from));
		}
		else {
			// The piece's end: the finer levels' vertices, and their indices after the coarser ones'.
			retire(chain.pieceVertex + chain.prefix[to], chain.prefix[from] - chain.prefix[to], chain.pieceIndex + chain.pieceIndices(to),
				chain.pieceIndices(from) - chain.pieceIndices(to));
		}
		chain.held = to;
		chain.heldSince = mFrame;
		writeEntries(chain);
	}

	void MeshVaoRegistry::retire(const uint32_t vertex, const uint32_t vertices, const uint32_t index, const uint32_t indices) {
		mPieceVertices -= vertices;
		mPieceIndices -= indices;
		mRetired.push_back({ mFrame, vertex, vertices, index, indices });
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
			for (uint32_t level = 0; level + 1 < chain.levels; ++level) {
				one.bytes[level] = chain.prefix[level] * kVertexBytes + uint64_t{ chain.pieceIndices(level) } * kIndexBytes;
			}
			const auto& entry = mMeshTable[chain.meshId];
			std::copy_n(entry.lodErrors, GpuMesh::kMaxLodErrors, one.errors.begin());
			std::copy_n(entry.lodLost, GpuMesh::kMaxLodErrors, one.lost.begin());
			one.need = chain.need;
			one.seen = chain.seen;
			one.held = chain.held;
			one.pinned = chain.pinned();
			if (MeshStreaming::wantedLevel(one, {}, screen) <= chain.held) {
				chain.wanted = now;
			}
			one.wanted = chain.wanted;
			out.push_back(one);
			ids.push_back(chain.meshId);
		}
		return out;
	}

	void MeshVaoRegistry::streamPlan(std::vector<std::pair<uint32_t, uint32_t>> changes, const size_t drops) {
		std::lock_guard lock(mMutex);
		mChanges = std::move(changes);
		mChangeNext = 0;
		mChangeDrops = (std::min)(drops, mChanges.size());
		mFinerLeft = mChanges.size() - mChangeDrops;
		// What the pieces hold once it is made: their region is laid to it.
		std::vector<uint32_t> level(mStreamed.size());
		for (size_t i = 0; i < mStreamed.size(); ++i) {
			level[i] = mStreamed[i].held;
		}
		for (const auto& [id, asked] : mChanges) {
			const auto it = mStreamedOf.find(id);
			if (it == mStreamedOf.end()) {
				continue;
			}
			// As streamFrame makes it: a chain held by what draws it by itself no coarser than that.
			const auto& chain = mStreamed[it->second];
			uint32_t to = (std::min)(asked, chain.levels - 1);
			if (const uint32_t pinned = chain.pinned(); pinned < MeshStreaming::kMostLevels) {
				if (chain.held <= pinned) {
					continue;
				}
				to = (std::min)(to, pinned);
			}
			level[it->second] = to;
		}
		mPlannedVertices = 0;
		mPlannedIndices = 0;
		for (size_t i = 0; i < mStreamed.size(); ++i) {
			const auto& chain = mStreamed[i];
			if (level[i] + 1 < chain.levels) {
				mPlannedVertices += chain.prefix[level[i]];
				mPlannedIndices += chain.pieceIndices(level[i]);
			}
		}
	}

	uint64_t MeshVaoRegistry::streamFrame(const uint64_t bytes, const uint32_t framesInFlight) {
		std::lock_guard lock(mMutex);
		++mFrame;
		mFramesInFlight = framesInFlight;
		// A piece let go of on a frame is read by the frames recorded before it, done once framesInFlight more have begun;
		// one more for what goes up with the frame after it.
		std::erase_if(mRetired, [&](const Retired& piece) {
			if (mFrame - piece.frame <= static_cast<uint64_t>(framesInFlight) + 1) {
				return false;
			}
			mFreeVertices.give(piece.vertex, piece.vertices);
			mFreeIndices.give(piece.index, piece.indices);
			return true;
		});
		// The pieces' region laid again smaller once it is half as large again as what the plan holds, and a few MiB more
		// than that: a little over it, it would be laid again back and forth.
		if (mStreams[0]) {
			const auto [wantVertices, wantIndices] = pieceRoom(0, 0);
			const auto over = [](const size_t room, const size_t want, const size_t least) { return room > want + want / 2 + least; };
			if (over(mPieceRoomVertices, wantVertices, kShrinkVertices) || over(mPieceRoomIndices, wantIndices, kShrinkIndices)) {
				relayout(mFixedRoomVertices, mFixedRoomIndices, (std::min)(wantVertices, mPieceRoomVertices), (std::min)(wantIndices, mPieceRoomIndices));
			}
		}
		uint64_t sent = 0;
		for (; mChangeNext < mChanges.size(); ++mChangeNext) {
			const auto [id, asked] = mChanges[mChangeNext];
			const auto it = mStreamedOf.find(id);
			if (it == mStreamedOf.end()) {
				continue;
			}
			auto& chain = mStreamed[it->second];
			uint32_t level = (std::min)(asked, chain.levels - 1);
			// Held by what draws it by itself: left as it is once it holds what that asks, made finer till then.
			if (const uint32_t pinned = chain.pinned(); pinned < MeshStreaming::kMostLevels) {
				if (chain.held <= pinned) {
					continue;
				}
				level = (std::min)(level, pinned);
			}
			if (level == chain.held) {
				continue;
			}
			if (level > chain.held) {
				coarsen(chain, level);
				continue;
			}
			const uint64_t cost = chain.prefix[level] * kVertexBytes + uint64_t{ chain.pieceIndices(level) } * kIndexBytes;
			if (sent > 0 && sent + cost > bytes) {
				break;
			}
			// No room even laid again: tried again on the next frame, once what is let go of is given back.
			if (!refine(chain, level)) {
				break;
			}
			sent += cost;
		}
		mFinerLeft = mChanges.size() - (std::max)(mChangeNext, mChangeDrops);
		return sent;
	}

	std::vector<std::pair<uint32_t, uint32_t>> MeshVaoRegistry::takeChanged() {
		std::lock_guard lock(mMutex);
		std::vector<std::pair<uint32_t, uint32_t>> out;
		out.swap(mChanged);
		return out;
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
		return chain.held <= level && chain.heldSince < mFrame;
	}

	MeshVaoRegistry::StreamStatus MeshVaoRegistry::streamStatus() {
		std::lock_guard lock(mMutex);
		StreamStatus status;
		status.fixedRoomBytes = mFixedRoomVertices * kVertexBytes + mFixedRoomIndices * kIndexBytes;
		status.pieceRoomBytes = mPieceRoomVertices * kVertexBytes + mPieceRoomIndices * kIndexBytes;
		status.capacityBytes = status.fixedRoomBytes + status.pieceRoomBytes;
		status.plannedBytes = mPlannedVertices * kVertexBytes + mPlannedIndices * kIndexBytes;
		status.fixedBytes = mFixedVertices * kVertexBytes + mFixedIndices * kIndexBytes;
		status.streamedBytes = mPieceVertices * kVertexBytes + mPieceIndices * kIndexBytes;
		for (const auto& piece : mRetired) {
			status.retiredBytes += piece.vertices * kVertexBytes + uint64_t{ piece.indices } * kIndexBytes;
		}
		status.freeBytes = mFreeVertices.free() * kVertexBytes + mFreeIndices.free() * kIndexBytes;
		status.largestFreeBytes = mFreeVertices.largest() * kVertexBytes + mFreeIndices.largest() * kIndexBytes;
		status.freePieces = mFreeVertices.pieces() + mFreeIndices.pieces();
		status.chains = mStreamed.size();
		for (const auto& chain : mStreamed) {
			++status.byHeld[(std::min)(chain.held, MeshStreaming::kMostLevels - 1)];
		}
		for (size_t i = mChangeNext; i < mChanges.size(); ++i) {
			const auto it = mStreamedOf.find(mChanges[i].first);
			if (it == mStreamedOf.end()) {
				continue;
			}
			const auto& chain = mStreamed[it->second];
			const uint32_t level = (std::min)(mChanges[i].second, chain.levels - 1);
			if (level != chain.held) {
				++status.changesLeft;
				status.finerLeft += level < chain.held ? 1 : 0;
			}
		}
		status.relaid = mRelaid;
		return status;
	}

	void MeshVaoRegistry::addClusters(const Mesh<Vertex3D>& mesh, RenderMeshData& data, GpuMesh& entry) {
		// A mesh the registry skins and its clusters do not, or the other way round (bones named, none weighed), is drawn
		// whole: the walk places a skinned mesh's clusters by the bones they name.
		if (!mesh.clusters || !*mesh.clusters || data.skinned != mesh.clusters->skinned) {
			return;
		}
		auto part = clusterPoolPart(*mesh.clusters, data.meshId, static_cast<uint32_t>(mClusters.size()), static_cast<uint32_t>(mClusterNodes.size()),
			static_cast<uint32_t>(mClusterVertices.size()), static_cast<uint32_t>(mClusterTriangles.size()), static_cast<uint32_t>(mClusterSkins.size()),
			data.firstVertex);
		if (part.widestTier > kClusterTier) {
			LogsModule::Logger::LOG_WARNING("MeshVaoRegistry: a mesh's clusters' walk holds %u nodes in a tier, past the cluster pass's %u: drawn whole",
				part.widestTier, kClusterTier);
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		static const char* const names[kClusterLists] = { "MeshVaoRegistry clusters", "MeshVaoRegistry cluster nodes",
			"MeshVaoRegistry cluster vertices", "MeshVaoRegistry cluster triangles", "MeshVaoRegistry cluster skins" };
		// Each list's new records after its others: written where they go, or the list made again, twice as large, whole.
		const auto put = [&](const ClusterList list, auto& all, const auto& added) {
			using Element = typename std::decay_t<decltype(all)>::value_type;
			const size_t first = all.size();
			all.insert(all.end(), added.begin(), added.end());
			auto& buffer = mClusterBuffers[list];
			if (!buffer || all.size() > mClusterCapacity[list]) {
				if (buffer) {
					// Frames already recorded may still read it; the RHI keeps it until they have finished.
					rhi->destroyBuffer(buffer);
				}
				mClusterCapacity[list] = (std::max)(all.size() * 2, size_t{ 1024 });
				Render::BufferDesc desc;
				desc.usage = Render::BufferUsage::Storage;
				desc.cpuAccess = Render::CpuAccess::None;
				desc.size = mClusterCapacity[list] * sizeof(Element);
				desc.debugName = names[list];
				buffer = rhi->createBuffer(desc);
				rhi->updateBuffer(buffer, 0, all.size() * sizeof(Element), all.data());
			}
			else if (!added.empty()) {
				rhi->updateBuffer(buffer, first * sizeof(Element), added.size() * sizeof(Element), all.data() + first);
			}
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
			mClusterBuffers[kClusterTriangles], mClusterBuffers[kClusterSkins] };
	}

	void MeshVaoRegistry::addPullBindings(Render::DescriptorSetLayoutDesc& layout) {
		for (const uint32_t binding : kPullBindings) {
			layout.bindings.emplace_back(binding, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
		}
	}

	void MeshVaoRegistry::bindPull(Render::RenderHardwareInterface& rhi, const Render::DescriptorSetHandle set) {
		const auto vertices = clusterBuffers().vertices;
		const auto places = mBoundStreams[VertexStreams::kPlace];
		const auto surfaces = mBoundStreams[VertexStreams::kSurface];
		const auto skins = mBoundStreams[VertexStreams::kSkin];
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

	void MeshVaoRegistry::writeVertices(const size_t first, const Vertex3D* vertices, const size_t count) const {
		if (count == 0 || !mStreams[0]) {
			return;
		}
		std::vector<VertexStreams::Place> places(count);
		std::vector<VertexStreams::Surface> surfaces(count);
		std::vector<VertexStreams::Skin> skins(count);
		VertexStreams::pack(vertices, count, places.data(), surfaces.data(), skins.data());
		auto* rhi = Engine::instance()->rhi();
		rhi->updateBuffer(mStreams[VertexStreams::kPlace], first * sizeof(VertexStreams::Place), count * sizeof(VertexStreams::Place), places.data());
		rhi->updateBuffer(mStreams[VertexStreams::kSurface], first * sizeof(VertexStreams::Surface), count * sizeof(VertexStreams::Surface), surfaces.data());
		rhi->updateBuffer(mStreams[VertexStreams::kSkin], first * sizeof(VertexStreams::Skin), count * sizeof(VertexStreams::Skin), skins.data());
	}

	void MeshVaoRegistry::bindVertexBuffers(const Render::CommandListHandle cmd) const {
		auto* rhi = Engine::instance()->rhi();
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			rhi->cmdBindVertexBuffer(cmd, stream, mBoundStreams[stream], 0);
		}
	}
}
