#include "MeshVaoRegistry.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <thread>

#include "ClusterMesh.h"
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
		constexpr size_t kInitialVertices = 1u << 18;
		constexpr size_t kInitialIndices = 1u << 20;
		// How much past half as much again as it is to hold a buffer is before it is made smaller: 4.5 MiB of vertices, 1 MiB
		// of indices.
		constexpr size_t kShrinkVertices = 1u << 16;
		constexpr size_t kShrinkIndices = 1u << 18;
		constexpr uint64_t kNone = MeshStreaming::FreeRanges::kNone;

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
		// The shared buffers are made and given out on the device's thread only (Render::DeviceThread): the buffers made
		// larger and the moves they record touch state the frame being recorded reads.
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
		// The meshes not put up yet: those held whole back to back in one range of each buffer, nearest the start, and the
		// streamed chains' coarsest levels in another -- each one's piece from then on --, so the buffers are made larger once
		// for all of them and each range goes up as one write. Put up one by one, a terrain's thousand chunks took seconds.
		std::vector<Mesh<Vertex3D>*> pending;
		size_t wholeVertices = 0;
		size_t wholeIndices = 0;
		size_t rootVertices = 0;
		size_t rootIndices = 0;
		for (auto* mesh : meshes) {
			const auto& data = mMeshVAO[mesh];
			if (data.meshId != 0 || (mesh->vertices.empty() && mesh->indices.empty())
				|| std::find(pending.begin(), pending.end(), mesh) != pending.end()) {
				continue;
			}
			pending.push_back(mesh);
			const auto [vertices, indices] = roomAtLoad(*mesh);
			(streamed(*mesh) ? rootVertices : wholeVertices) += vertices;
			(streamed(*mesh) ? rootIndices : wholeIndices) += indices;
		}
		if (pending.empty()) {
			return;
		}
		uint32_t wholeVertex = 0;
		uint32_t wholeIndex = 0;
		uint32_t rootVertex = 0;
		uint32_t rootIndex = 0;
		// Offsets are uint32 in RenderMeshData, the mesh table and the draw commands. Past that the meshes are left
		// unuploaded (meshId 0, never drawn) instead of wrapping onto the start of the buffers.
		// What is taken is written once all is: a buffer laid again in between -- the roots' room made after the whole
		// meshes' was taken -- keeps it where it is and copies none of it, or the old buffer's bytes would land on the
		// written ones.
		const bool whole = (wholeVertices == 0 && wholeIndices == 0) || takeWhole(wholeVertices, wholeIndices, wholeVertex, wholeIndex, true);
		if (whole) {
			mUnwritten[0] = { wholeVertex, wholeVertices };
			mUnwritten[1] = { wholeIndex, wholeIndices };
		}
		const bool roots = (rootVertices == 0 && rootIndices == 0) || takeRoots(rootVertices, rootIndices, rootVertex, rootIndex);
		mUnwritten = {};
		if (!whole || !roots) {
			LogsModule::Logger::LOG_ERROR("MeshVaoRegistry: shared buffers are full (%zu vertices, %zu indices more), meshes not uploaded",
				whole ? rootVertices : wholeVertices, whole ? rootIndices : wholeIndices);
		}
		std::vector<Vertex3D> wholeData;
		std::vector<uint32_t> wholeList;
		std::vector<Vertex3D> rootData;
		std::vector<uint32_t> rootList;
		wholeData.reserve(wholeVertices);
		wholeList.reserve(wholeIndices);
		rootData.reserve(rootVertices);
		rootList.reserve(rootIndices);
		// In the order asked: their ids one after another as they were.
		for (auto* mesh : pending) {
			if (streamed(*mesh)) {
				if (roots) {
					place(mesh, mMeshVAO[mesh], rootVertex + static_cast<uint32_t>(rootData.size()), rootIndex + static_cast<uint32_t>(rootList.size()),
						rootData, rootList);
				}
			}
			else if (whole) {
				place(mesh, mMeshVAO[mesh], wholeVertex + static_cast<uint32_t>(wholeData.size()), wholeIndex + static_cast<uint32_t>(wholeList.size()),
					wholeData, wholeList);
			}
		}
		std::lock_guard write(mWriteMutex);
		writeVertices(wholeVertex, wholeData.data(), wholeData.size());
		writeIndices(wholeIndex, wholeList.data(), wholeList.size());
		writeVertices(rootVertex, rootData.data(), rootData.size());
		writeIndices(rootIndex, rootList.data(), rootList.size());
		mSentBytes += (wholeData.size() + rootData.size()) * kVertexBytes + (wholeList.size() + rootList.size()) * kIndexBytes;
	}

	void MeshVaoRegistry::reserve(const size_t vertices, const size_t indices) {
		if (!Render::DeviceThread::here()) {
			Render::DeviceThread::run([vertices, indices] { MeshVaoRegistry::instance()->reserve(vertices, indices); }, "Mesh room");
			return;
		}
		std::unique_lock lock(mMutex);
		// Made that much larger at once where no free range is that long: what is about to be put up is known, none to spare.
		if (!mStreams[0] || mFreeVertices.largest() < vertices) {
			grow(true, vertices, false);
		}
		if (!mIndexBuffer || mFreeIndices.largest() < indices) {
			grow(false, indices, false);
		}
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

	bool MeshVaoRegistry::takeWhole(const size_t vertices, const size_t indices, uint32_t& vertex, uint32_t& index, const bool spare) {
		uint64_t atVertex = 0;
		uint64_t atIndex = 0;
		if (!take(true, vertices, true, spare, atVertex)) {
			return false;
		}
		if (!take(false, indices, true, spare, atIndex)) {
			mFreeVertices.give(atVertex, vertices);
			return false;
		}
		vertex = static_cast<uint32_t>(atVertex);
		index = static_cast<uint32_t>(atIndex);
		mWholeVertices += vertices;
		mWholeIndices += indices;
		return true;
	}

	bool MeshVaoRegistry::takeRoots(const size_t vertices, const size_t indices, uint32_t& vertex, uint32_t& index) {
		uint64_t atVertex = 0;
		uint64_t atIndex = 0;
		if (!take(true, vertices, false, false, atVertex)) {
			return false;
		}
		if (!take(false, indices, false, false, atIndex)) {
			mFreeVertices.give(atVertex, vertices);
			return false;
		}
		vertex = static_cast<uint32_t>(atVertex);
		index = static_cast<uint32_t>(atIndex);
		return true;
	}

	bool MeshVaoRegistry::take(const bool vertices, const uint64_t count, const bool first, const bool spare, uint64_t& at) {
		auto& free = vertices ? mFreeVertices : mFreeIndices;
		const auto takeFree = [&] { return first ? free.takeFirst(count) : free.take(count); };
		if (mStreams[0] && mIndexBuffer) {
			at = takeFree();
			if (at != kNone) {
				return true;
			}
		}
		if (!grow(vertices, count, spare)) {
			return false;
		}
		at = takeFree();
		return at != kNone;
	}

	bool MeshVaoRegistry::grow(const bool vertices, const uint64_t count, const bool spare) {
		auto& free = vertices ? mFreeVertices : mFreeIndices;
		const uint64_t room = vertices ? mVertexRoom : mIndexRoom;
		// What is held up to the free range at its end, and the ask after it; a quarter to spare where models are put up a few
		// at a time.
		const uint64_t tail = room - free.endingAt(room) + count;
		const auto [wantVertices, wantIndices] = roomWanted(vertices ? count : 0, vertices ? 0 : count);
		// A quarter larger at least: each time is a copy of all it holds. Within its share of the budget, unless what it holds
		// and is asked for is past it -- laid again, that is all it needs.
		const uint64_t initial = vertices ? kInitialVertices : kInitialIndices;
		const uint64_t least = (std::max)({ room - free.free() + count, vertices ? mPlannedVertices : mPlannedIndices, initial });
		const uint64_t larger = (std::max)({ vertices ? wantVertices : wantIndices, spare ? tail + tail / 4 : tail, room + room / 4, initial });
		const uint64_t grown = (std::max)(least, (std::min)(larger, roomMost(vertices)));
		if (grown > UINT32_MAX) {
			return false;
		}
		// The other made at first, where neither is yet.
		const bool none = !mStreams[0] || !mIndexBuffer;
		// For the plan alone, a step too short to be worth a copy of all it holds is not made: what it adds waits for room
		// within the buffer as it is.
		if (count == 0 && !none && grown < room + room / 8) {
			return true;
		}
		const uint64_t vertexRoom = vertices ? (std::max)(grown, mVertexRoom) : none ? (std::max)(mVertexRoom, uint64_t{ kInitialVertices }) : mVertexRoom;
		const uint64_t indexRoom = vertices ? none ? (std::max)(mIndexRoom, uint64_t{ kInitialIndices }) : mIndexRoom : (std::max)(grown, mIndexRoom);
		// At its share of the budget already, an ask lays it again as large as it is: what is free gathers at its end.
		if (none || vertexRoom != mVertexRoom || indexRoom != mIndexRoom || count > 0) {
			resize(vertexRoom, indexRoom, vertices ? count : 0, vertices ? 0 : count);
		}
		return true;
	}

	uint64_t MeshVaoRegistry::roomMost(const bool vertices) const {
		if (mBudget == UINT64_MAX) {
			return UINT64_MAX;
		}
		const uint64_t other = vertices ? mIndexRoom * kIndexBytes : mVertexRoom * kVertexBytes;
		return mBudget > other ? (mBudget - other) / (vertices ? kVertexBytes : kIndexBytes) : 0;
	}

	std::pair<uint64_t, uint64_t> MeshVaoRegistry::roomWanted(const uint64_t vertices, const uint64_t indices) const {
		const uint64_t usedVertices = mVertexRoom - mFreeVertices.free();
		const uint64_t usedIndices = mIndexRoom - mFreeIndices.free();
		const uint64_t wantVertices = (std::max)(mPlannedVertices, usedVertices + vertices);
		const uint64_t wantIndices = (std::max)(mPlannedIndices, usedIndices + indices);
		return { wantVertices + wantVertices / 8, wantIndices + wantIndices / 8 };
	}

	void MeshVaoRegistry::resize(const uint64_t vertexRoom, const uint64_t indexRoom, const uint64_t vertexAsk, const uint64_t indexAsk) {
		SFE_PROFILE_ZONE("Mesh pool laid again");
		auto* rhi = Engine::instance()->rhi();
		// No change on its way writes while the buffers are made anew: what one wrote before is copied with the rest, one that
		// writes after writes where its piece is laid now.
		std::lock_guard write(mWriteMutex);
		const bool vertexAnew = vertexRoom != mVertexRoom || !mStreams[0] || vertexAsk > 0;
		const bool indexAnew = indexRoom != mIndexRoom || !mIndexBuffer || indexAsk > 0;
		if (!vertexAnew && !indexAnew) {
			return;
		}
		Move move;
		std::copy(std::begin(mStreams), std::end(mStreams), move.fromStreams.begin());
		std::copy(std::begin(mStreams), std::end(mStreams), move.toStreams.begin());
		move.fromIndices = mIndexBuffer;
		move.toIndices = mIndexBuffer;
		bool moving = false;
		if (vertexAnew) {
			const bool had = static_cast<bool>(mStreams[0]);
			const uint64_t room = layAgain(true, vertexRoom, vertexAsk, move.vertices);
			SFE_PROFILE_ZONE("Mesh pool buffers made");
			const size_t strides[VertexStreams::kCount] = { sizeof(VertexStreams::Place), sizeof(VertexStreams::Surface), sizeof(VertexStreams::Skin) };
			const char* names[VertexStreams::kCount] = { "MeshVaoRegistry places", "MeshVaoRegistry surfaces", "MeshVaoRegistry skins" };
			for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
				Render::BufferDesc desc;
				// Read as words too, by a clustered group's vertex shader (sfe_vertex_input.glsl).
				desc.usage = Render::BufferUsage::Vertex | Render::BufferUsage::Storage;
				desc.cpuAccess = Render::CpuAccess::None;
				desc.size = (std::max)(room, uint64_t{ 1 }) * strides[stream];
				desc.debugName = names[stream];
				mStreams[stream] = rhi->createBuffer(desc);
				move.toStreams[stream] = mStreams[stream];
			}
			if (had) {
				for (const auto& run : move.vertices) {
					mMovedBytes += run.count * kVertexBytes;
				}
				mMovedFrom.insert(mMovedFrom.end(), move.fromStreams.begin(), move.fromStreams.end());
				moving = true;
			}
			mVertexRoom = room;
		}
		if (indexAnew) {
			const bool had = static_cast<bool>(mIndexBuffer);
			const uint64_t room = layAgain(false, indexRoom, indexAsk, move.indices);
			SFE_PROFILE_ZONE("Mesh pool buffers made");
			Render::BufferDesc desc;
			desc.usage = Render::BufferUsage::Index;
			desc.cpuAccess = Render::CpuAccess::None;
			desc.size = (std::max)(room, uint64_t{ 1 }) * sizeof(uint32_t);
			desc.debugName = "MeshVaoRegistry shared EBO";
			mIndexBuffer = rhi->createBuffer(desc);
			move.toIndices = mIndexBuffer;
			if (had) {
				for (const auto& run : move.indices) {
					mMovedBytes += run.count * kIndexBytes;
				}
				mMovedFrom.push_back(move.fromIndices);
				moving = true;
			}
			mIndexRoom = room;
		}
		++mResized;
		if (moving) {
			// Every piece laid again: drawn where it lies now from the frame the move is recorded with.
			SFE_PROFILE_ZONE("Mesh pool entries written");
			for (const auto& chain : mStreamed) {
				if (chain.held < chain.levels) {
					writeEntries(chain);
				}
			}
			mMoves.push_back(std::move(move));
		}
	}

	uint64_t MeshVaoRegistry::layAgain(const bool vertices, const uint64_t want, const uint64_t ask, std::vector<Run>& runs) {
		SFE_PROFILE_ZONE("Mesh pool laid out");
		auto& free = vertices ? mFreeVertices : mFreeIndices;
		const size_t b = vertices ? 0 : 1;
		const uint64_t room = vertices ? mVertexRoom : mIndexRoom;
		const bool had = vertices ? static_cast<bool>(mStreams[0]) : static_cast<bool>(mIndexBuffer);
		mClearedBy[b] = 0;
		mWaitSince[b] = 0;
		if (!had) {
			const uint64_t made = (std::max)(want, ask);
			free = {};
			if (made > 0) {
				free.give(0, made);
			}
			return made;
		}
		// What lies in the buffer now and goes with it: each chain's piece -- the levels it holds, and the rest a change on its way
		// writes, copied too where it has written it --, laid anew; and whatever is neither free, nor let go of (read by the
		// frames in flight from these buffers alone), nor a piece -- the meshes held whole --, where it is. What is free, or
		// taken after this, is not copied: a write asked this frame lands before the frame's list, and so before the copy.
		struct Laying {
			uint32_t chain = 0;
			Change* change = nullptr;
			uint64_t at = 0;       // the levels held, where
			uint64_t held = 0;     // and how many units
			uint64_t from = 0;     // a change's: the part it writes, where
			uint64_t writes = 0;   // and how many units
		};
		std::vector<Change*> changeOf(mStreamed.size(), nullptr);
		for (const auto& change : mOnTheirWay) {
			changeOf[change->chain] = change.get();
		}
		std::vector<std::pair<uint64_t, uint64_t>> known(free.ranges().begin(), free.ranges().end());
		for (const auto& piece : mRetired) {
			known.emplace_back(vertices ? piece.vertex : piece.index, vertices ? piece.vertices : piece.indices);
		}
		std::vector<Laying> laying;
		std::vector<uint64_t> sizes;
		for (uint32_t i = 0; i < mStreamed.size(); ++i) {
			const auto& chain = mStreamed[i];
			const auto units = [&](const uint32_t level) -> uint64_t { return vertices ? chain.pieceVertices(level) : chain.pieceIndices(level); };
			Laying one{ i, changeOf[i], vertices ? chain.pieceVertex : chain.pieceIndex, chain.held < chain.levels ? units(chain.held) : 0u };
			uint64_t size = one.held;
			if (one.held > 0) {
				known.emplace_back(one.at, one.held);
			}
			if (one.change) {
				const uint64_t from = units(one.change->from);
				const uint64_t to = units(one.change->to);
				const uint64_t place = vertices ? one.change->vertex : one.change->index;
				// What it took: the whole piece where it is moved (or held none), else the rest after the piece.
				const bool moves = vertices ? one.change->movesVertices : one.change->movesIndices;
				if (moves || from == 0) {
					known.emplace_back(place, to);
				}
				else {
					known.emplace_back(place + from, to - from);
				}
				one.from = place + from;
				one.writes = one.change->written ? to - from : 0u;
				size = to;
			}
			if (size > 0) {
				laying.push_back(one);
				sizes.push_back(size);
			}
		}
		std::sort(known.begin(), known.end());
		std::vector<MeshStreaming::Piece> fixed;
		uint64_t reached = 0;
		for (const auto& [first, count] : known) {
			if (count == 0) {
				continue;
			}
			if (first > reached) {
				fixed.push_back({ reached, first - reached });
			}
			reached = (std::max)(reached, first + count);
		}
		if (reached < room) {
			fixed.push_back({ reached, room - reached });
		}
		auto laid = MeshStreaming::layAgain(fixed, sizes, want, ask);
		// What stays where it is copied, but what was taken and is not written yet (initMeshes).
		const auto& unwritten = mUnwritten[vertices ? 0 : 1];
		for (const auto& range : fixed) {
			const uint64_t end = range.first + range.count;
			const uint64_t skipFrom = (std::clamp)(unwritten.first, range.first, end);
			const uint64_t skipTo = (std::clamp)(unwritten.first + unwritten.count, skipFrom, end);
			if (skipFrom > range.first) {
				runs.push_back({ range.first, range.first, skipFrom - range.first });
			}
			if (end > skipTo) {
				runs.push_back({ skipTo, skipTo, end - skipTo });
			}
		}
		for (size_t k = 0; k < laying.size(); ++k) {
			const auto& one = laying[k];
			const uint64_t at = laid.at[k];
			auto& chain = mStreamed[one.chain];
			if (one.held > 0) {
				runs.push_back({ one.at, at, one.held });
			}
			if (one.change) {
				const uint64_t from = vertices ? chain.pieceVertices(one.change->from) : chain.pieceIndices(one.change->from);
				if (one.writes > 0) {
					runs.push_back({ one.from, at + from, one.writes });
				}
				// It writes the rest, or has, right after what the piece holds: nothing is copied once it is made.
				(vertices ? one.change->vertex : one.change->index) = static_cast<uint32_t>(at);
				(vertices ? one.change->movesVertices : one.change->movesIndices) = false;
			}
			(vertices ? chain.pieceVertex : chain.pieceIndex) = static_cast<uint32_t>(at);
			chain.movedOn = mFrame;
		}
		// What was let go of lies in the old buffers alone, read there by the frames in flight.
		for (auto& piece : mRetired) {
			(vertices ? piece.vertices : piece.indices) = 0;
		}
		free = std::move(laid.free);
		return laid.room;
	}

	void MeshVaoRegistry::recordMoves(const Render::CommandListHandle cmd) {
		std::vector<Move> moves;
		std::vector<Render::BufferHandle> from;
		{
			std::lock_guard lock(mMutex);
			if (!mSealed) {
				seal();
			}
			// The moves asked before the table went up, and the buffers they leave; those after are the next frame's.
			moves.assign(std::make_move_iterator(mMoves.begin()), std::make_move_iterator(mMoves.begin() + static_cast<std::ptrdiff_t>(mSealedMoves)));
			mMoves.erase(mMoves.begin(), mMoves.begin() + static_cast<std::ptrdiff_t>(mSealedMoves));
			from.assign(mMovedFrom.begin(), mMovedFrom.begin() + static_cast<std::ptrdiff_t>(mSealedFrom));
			mMovedFrom.erase(mMovedFrom.begin(), mMovedFrom.begin() + static_cast<std::ptrdiff_t>(mSealedFrom));
			mSealed = false;
			mSealedMoves = 0;
			mSealedFrom = 0;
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
		// In the order they were asked: a buffer made larger after a piece was moved in it copies what the move wrote, a
		// piece moved after reads what the larger one was filled with.
		for (const auto& move : moves) {
			// After what the writes and the moves before wrote.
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

	void MeshVaoRegistry::copyWithin(const bool vertices, const uint64_t from, const uint64_t to, const uint64_t count) {
		if (count == 0 || from == to) {
			return;
		}
		// The pieces moved in a frame each go from where it lay into what was free: none reads what another writes, so they
		// are one move, after whatever was asked before them.
		const bool same = mMoves.size() > (mSealed ? mSealedMoves : 0) && mMoves.back().fromIndices == mIndexBuffer && mMoves.back().toIndices == mIndexBuffer
			&& std::equal(std::begin(mStreams), std::end(mStreams), mMoves.back().fromStreams.begin())
			&& std::equal(std::begin(mStreams), std::end(mStreams), mMoves.back().toStreams.begin());
		if (!same) {
			Move move;
			std::copy(std::begin(mStreams), std::end(mStreams), move.fromStreams.begin());
			std::copy(std::begin(mStreams), std::end(mStreams), move.toStreams.begin());
			move.fromIndices = mIndexBuffer;
			move.toIndices = mIndexBuffer;
			mMoves.push_back(std::move(move));
		}
		(vertices ? mMoves.back().vertices : mMoves.back().indices).push_back({ from, to, count });
		mMovedBytes += count * (vertices ? kVertexBytes : kIndexBytes);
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

		// Streamed: its coarsest level here, its piece, in level order; the finer ones as the plan asks (streamFrame).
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
		chain.pieceVertex = vertex;
		chain.pieceIndex = index;
		chain.held = coarsest;
		chain.heldSince = mFrame;
		chain.movedOn = mFrame;
		for (uint32_t place = 0; place < chain.prefix[coarsest]; ++place) {
			vertices.push_back(mesh->vertices[order.vertices[place]]);
		}
		MeshStreaming::remap(order, levelIndices(*mesh, coarsest), indices);
		for (uint32_t level = 0; level < chain.levels; ++level) {
			GpuMesh one = entry;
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
		for (uint32_t l = level; l < levels; ++l) {
			count += indices[l];
		}
		return count;
	}

	void MeshVaoRegistry::writeEntries(const Streamed& chain) {
		const bool holding = chain.held < chain.levels;
		for (uint32_t level = 0; level < chain.levels; ++level) {
			auto& entry = mMeshTable[chain.meshId + level];
			// As the frame being drawn has it, where it was sent up with it.
			if (chain.meshId + level < mSealedCount) {
				mDrawnBefore.try_emplace(chain.meshId + level, entry);
			}
			entry.lodHeld = chain.held;
			entry.vertexCount = chain.prefix[level];
			entry.indexCount = chain.indices[level];
			if (holding) {
				// A level finer than held, which no copy is drawn at (lodHeld), where the finest held lies.
				entry.firstVertex = chain.pieceVertex;
				entry.firstIndex = chain.pieceIndex + chain.pieceIndices((std::max)(level, chain.held) + 1);
			}
			else {
				entry.firstVertex = 0;
				entry.firstIndex = 0;
			}
		}
		mChanged.emplace_back(chain.meshId, chain.levels);
	}

	MeshVaoRegistry::Room MeshVaoRegistry::roomFor(Streamed& chain, const uint32_t level, Change& change) {
		const bool holding = chain.held < chain.levels;
		// Each buffer: the piece's end where that is free (or nothing is added), else a range it is moved to.
		struct Taken {
			bool ok = false;
			uint64_t first = 0;
			uint64_t count = 0;
			uint32_t at = 0;
			bool moves = false;
		};
		const auto spot = [&](const bool vertices) {
			auto& free = vertices ? mFreeVertices : mFreeIndices;
			const uint64_t from = vertices ? chain.pieceVertices(chain.held) : chain.pieceIndices(chain.held);
			const uint64_t to = vertices ? chain.pieceVertices(level) : chain.pieceIndices(level);
			const uint64_t start = vertices ? chain.pieceVertex : chain.pieceIndex;
			Taken taken;
			if (holding && free.takeAt(start + from, to - from)) {
				taken = { true, start + from, to - from, static_cast<uint32_t>(start), false };
			}
			else if (const uint64_t at = free.take(to); at != kNone) {
				taken = { true, at, to, static_cast<uint32_t>(at), holding && from > 0 };
			}
			return taken;
		};
		const auto giveBack = [&](const bool vertices, const Taken& taken) {
			if (taken.ok) {
				(vertices ? mFreeVertices : mFreeIndices).give(taken.first, taken.count);
			}
		};
		for (int attempt = 0; attempt < 2; ++attempt) {
			const Taken vertices = spot(true);
			const Taken indices = spot(false);
			if (vertices.ok && indices.ok) {
				change.vertex = vertices.at;
				change.movesVertices = vertices.moves;
				change.index = indices.at;
				change.movesIndices = indices.moves;
				for (const bool kind : { true, false }) {
					mWaitSince[kind ? 0 : 1] = 0;
				}
				return Room::Taken;
			}
			giveBack(true, vertices);
			giveBack(false, indices);
			// Short of room in one or both: wait for what was let go of or moved out of the way, clear a stretch, or make the
			// buffer larger and try again.
			for (const bool kind : { true, false }) {
				if ((kind ? vertices : indices).ok) {
					continue;
				}
				const size_t b = kind ? 0 : 1;
				auto& free = kind ? mFreeVertices : mFreeIndices;
				const uint64_t need = kind ? chain.pieceVertices(level) : chain.pieceIndices(level);
				if (mClearedBy[b] != 0) {
					return Room::Wait;
				}
				uint64_t retired = 0;
				for (const auto& piece : mRetired) {
					retired += kind ? piece.vertices : piece.indices;
				}
				// What was let go of is given back once the frames in flight then are done: waited for while it and the free
				// room would hold the ask, as long as that takes at most -- it may come back in pieces too short still.
				if (retired > 0 && free.free() + retired >= need) {
					if (mWaitSince[b] == 0) {
						mWaitSince[b] = mFrame;
					}
					if (mFrame - mWaitSince[b] <= static_cast<uint64_t>(mFramesInFlight) + 1) {
						return Room::Wait;
					}
				}
				mWaitSince[b] = 0;
				// Room enough free in all but in ranges too short: one stretch cleared for every refine of the frame short of
				// room (streamFrame), which they wait for together.
				if (free.free() >= need) {
					mShort[b] += need;
					return Room::Wait;
				}
				// Not enough in all, at the budget's bound (no step worth a copy left to grow by): what was let go of and the
				// changes on their way, each letting go of its old place once made, waited for as long as they last -- the
				// plan, an eighth inside the budget, fits once they are done. Else, or with none: the buffer made larger.
				const uint64_t room = kind ? mVertexRoom : mIndexRoom;
				if (room + room / 8 > roomMost(kind) && (retired > 0 || !mOnTheirWay.empty())) {
					return Room::Wait;
				}
				if (!grow(kind, need, false)) {
					return Room::NoRoom;
				}
			}
		}
		return Room::Wait;
	}

	std::vector<MeshStreaming::Piece> MeshVaoRegistry::movable(const bool vertices, std::vector<uint32_t>& chains) const {
		std::vector<MeshStreaming::Piece> pieces;
		chains.clear();
		for (uint32_t i = 0; i < mStreamed.size(); ++i) {
			const auto& chain = mStreamed[i];
			if (chain.held >= chain.levels || chain.busy || chain.movedOn == mFrame) {
				continue;
			}
			const uint64_t count = vertices ? chain.pieceVertices(chain.held) : chain.pieceIndices(chain.held);
			if (count > 0) {
				pieces.push_back({ vertices ? chain.pieceVertex : chain.pieceIndex, count });
				chains.push_back(i);
			}
		}
		return pieces;
	}

	bool MeshVaoRegistry::clear(const bool vertices, const uint64_t count) {
		auto& free = vertices ? mFreeVertices : mFreeIndices;
		std::vector<uint32_t> chains;
		const auto pieces = movable(vertices, chains);
		const auto made = MeshStreaming::clearing(free, pieces, count);
		if (made.first == kNone || made.count == 0) {
			return false;
		}
		// The stretch's free ranges taken, its pieces moved out -- each a copy on the device, read from the next frame on --,
		// and the stretch let go of whole, so it is given back as one once no frame in flight reads it.
		const uint64_t end = made.first + made.count;
		std::vector<std::pair<uint64_t, uint64_t>> within;
		auto it = free.ranges().upper_bound(made.first);
		if (it != free.ranges().begin()) {
			--it;
		}
		for (; it != free.ranges().end() && it->first < end; ++it) {
			const uint64_t from = (std::max)(it->first, made.first);
			const uint64_t to = (std::min)(it->first + it->second, end);
			if (to > from) {
				within.emplace_back(from, to - from);
			}
		}
		for (const auto& [at, length] : within) {
			free.takeAt(at, length);
		}
		for (size_t k = 0; k < made.moved.size(); ++k) {
			auto& chain = mStreamed[chains[made.moved[k]]];
			const auto& piece = pieces[made.moved[k]];
			free.takeAt(made.to[k], piece.count);
			copyWithin(vertices, piece.first, made.to[k], piece.count);
			(vertices ? chain.pieceVertex : chain.pieceIndex) = static_cast<uint32_t>(made.to[k]);
			chain.movedOn = mFrame;
			writeEntries(chain);
		}
		const auto start = static_cast<uint32_t>(made.first);
		const auto length = static_cast<uint32_t>(made.count);
		mRetired.push_back(vertices ? Retired{ mFrame, start, length, 0, 0 } : Retired{ mFrame, 0, 0, start, length });
		mClearedBy[vertices ? 0 : 1] = mFrame + mFramesInFlight + 2;
		++mClearings;
		return true;
	}

	bool MeshVaoRegistry::refine(Streamed& chain, const uint32_t level) {
		auto change = std::make_shared<Change>();
		if (roomFor(chain, level, *change) != Room::Taken) {
			return false;
		}
		change->chain = mStreamedOf[chain.meshId];
		change->mesh = chain.mesh;
		change->levels = chain.levels;
		change->prefix = chain.prefix;
		change->indices = chain.indices;
		change->from = chain.held;
		change->to = level;
		change->bytes = (chain.pieceVertices(level) - chain.pieceVertices(chain.held)) * kVertexBytes
			+ uint64_t{ chain.pieceIndices(level) - chain.pieceIndices(chain.held) } * kIndexBytes;
		chain.busy = true;
		chain.going = level;
		mOnTheirWay.push_back(change);
		const auto run = [change] {
			int waiting = Change::kWaiting;
			if (change->state.compare_exchange_strong(waiting, Change::kRunning)) {
				MeshVaoRegistry::instance()->makeReady(*change);
				change->state = Change::kWritten;
			}
		};
		if (!Tasks::run(run, Tasks::Priority::Normal, "Mesh level made ready").valid()) {
			run();
		}
		return true;
	}

	void MeshVaoRegistry::makeReady(Change& change) {
		SFE_PROFILE_ZONE("Mesh level made ready");
		const auto& mesh = *change.mesh;
		const auto order = levelOrderOf(mesh);
		const bool holding = change.from < change.levels;
		const uint32_t vertexFrom = holding ? change.prefix[change.from] : 0u;
		const uint32_t vertexTo = change.prefix[change.to];
		uint32_t indexFrom = 0;
		for (uint32_t level = change.from; level < change.levels; ++level) {
			indexFrom += change.indices[level];
		}
		std::vector<Vertex3D> vertices;
		vertices.reserve(vertexTo - vertexFrom);
		for (uint32_t place = vertexFrom; place < vertexTo; ++place) {
			vertices.push_back(mesh.vertices[order.vertices[place]]);
		}
		// The finer levels' indices after those held, the coarsest of them first.
		std::vector<uint32_t> indices;
		for (uint32_t level = holding ? change.from : change.levels; level-- > change.to;) {
			MeshStreaming::remap(order, levelIndices(mesh, level), indices);
		}
		std::lock_guard write(mWriteMutex);
		writeVertices(change.vertex + size_t{ vertexFrom }, vertices.data(), vertices.size());
		writeIndices(change.index + size_t{ indexFrom }, indices.data(), indices.size());
		change.written = true;
	}

	void MeshVaoRegistry::makeReadyChanges() {
		std::erase_if(mOnTheirWay, [&](const std::shared_ptr<Change>& change) {
			if (change->state.load() != Change::kWritten) {
				return false;
			}
			auto& chain = mStreamed[change->chain];
			const uint32_t vertices = chain.pieceVertices(change->from);
			const uint32_t indices = chain.pieceIndices(change->from);
			// What it held moved where the change wrote the rest after it, and let go of where it lay.
			if (change->movesVertices) {
				copyWithin(true, chain.pieceVertex, change->vertex, vertices);
				retire(chain.pieceVertex, vertices, 0, 0);
			}
			if (change->movesIndices) {
				copyWithin(false, chain.pieceIndex, change->index, indices);
				retire(0, 0, chain.pieceIndex, indices);
			}
			chain.pieceVertex = change->vertex;
			chain.pieceIndex = change->index;
			chain.held = change->to;
			chain.busy = false;
			chain.heldSince = mFrame;
			chain.movedOn = mFrame;
			mSentBytes += change->bytes;
			writeEntries(chain);
			return true;
		});
	}

	void MeshVaoRegistry::coarsen(Streamed& chain, const uint32_t level) {
		const uint32_t from = chain.held;
		const uint32_t to = (std::min)(level, chain.levels);
		if (to >= chain.levels) {
			retire(chain.pieceVertex, chain.pieceVertices(from), chain.pieceIndex, chain.pieceIndices(from));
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
		if (vertices > 0 || indices > 0) {
			mRetired.push_back({ mFrame, vertex, vertices, index, indices });
		}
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
			std::copy_n(entry.lodErrors, GpuMesh::kMaxLodErrors, one.errors.begin());
			std::copy_n(entry.lodLost, GpuMesh::kMaxLodErrors, one.lost.begin());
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
		mBudget = budget;
		mChanges = std::move(changes);
		mFinerLeft = mChanges.size() - (std::min)(drops, mChanges.size()) + mOnTheirWay.size();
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
		mPlannedVertices = mWholeVertices;
		mPlannedIndices = mWholeIndices;
		for (size_t i = 0; i < mStreamed.size(); ++i) {
			mPlannedVertices += mStreamed[i].pieceVertices(level[i]);
			mPlannedIndices += mStreamed[i].pieceIndices(level[i]);
		}
		mShrinkCheck = true;
	}

	uint64_t MeshVaoRegistry::streamFrame(const uint64_t bytes, const uint32_t framesInFlight) {
		SFE_PROFILE_ZONE("Mesh streaming frame");
		std::lock_guard lock(mMutex);
		++mFrame;
		mFramesInFlight = framesInFlight;
		// A stretch let go of on a frame is read by the frames recorded before it, done once framesInFlight more have begun;
		// one more for what goes up with the frame after it.
		std::erase_if(mRetired, [&](const Retired& piece) {
			if (mFrame - piece.frame <= static_cast<uint64_t>(framesInFlight) + 1) {
				return false;
			}
			mFreeVertices.give(piece.vertex, piece.vertices);
			mFreeIndices.give(piece.index, piece.indices);
			// An end of a buffer it frees may let it be made smaller.
			mShrinkCheck = true;
			return true;
		});
		for (auto& by : mClearedBy) {
			by = by != 0 && mFrame >= by ? 0 : by;
		}
		makeReadyChanges();
		// The buffers made as large as the plan holds, and an eighth more, as soon as it holds more, laid again so: what it
		// adds finds its room free at their end, none waiting for a stretch cleared for it. By the plan alone: what is let go
		// of and still read comes and goes with the frames, and the room it takes for them is made as it is short.
		if (mStreams[0] && mIndexBuffer) {
			if (mPlannedVertices + mPlannedVertices / 8 > mVertexRoom) {
				grow(true, 0, false);
			}
			if (mPlannedIndices + mPlannedIndices / 8 > mIndexRoom) {
				grow(false, 0, false);
			}
		}

		uint64_t onTheirWay = 0;
		for (const auto& change : mOnTheirWay) {
			onTheirWay += change->bytes;
		}
		uint64_t begun = 0;
		size_t finer = 0;
		size_t kept = 0;
		bool full = false;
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
		mFinerLeft = finer + mOnTheirWay.size();
		// One stretch cleared for all the refines short of room, or the buffer made larger where none can be.
		for (const bool kind : { true, false }) {
			auto& shortOf = mShort[kind ? 0 : 1];
			if (shortOf > 0 && mClearedBy[kind ? 0 : 1] == 0 && !clear(kind, shortOf)) {
				grow(kind, shortOf, false);
			}
			shortOf = 0;
		}
		// After the levels let go of this frame: no piece moved out of the way that was about to be made smaller.
		shrink();
		return begun;
	}

	void MeshVaoRegistry::shrink() {
		if (!mStreams[0] || !mIndexBuffer || !mShrinkCheck) {
			return;
		}
		mShrinkCheck = false;
		// A buffer made smaller once it is half as large again as what it is to hold, and a few MiB more than that: a little
		// over it, it would be made smaller and larger back and forth. Laid again as it is made, what it holds comes before its
		// end whatever lay there.
		const auto [wantVertices, wantIndices] = roomWanted(0, 0);
		const uint64_t vertices = (std::max)(wantVertices, uint64_t{ kInitialVertices });
		const uint64_t indices = (std::max)(wantIndices, uint64_t{ kInitialIndices });
		// Past the budget together, made larger past it for what was held and asked at once: both made as roomWanted asks
		// once that is inside it.
		const bool over = mBudget != UINT64_MAX && mVertexRoom * kVertexBytes + mIndexRoom * kIndexBytes > mBudget
			&& vertices * kVertexBytes + indices * kIndexBytes <= mBudget;
		const bool smallerVertices = mVertexRoom > vertices + vertices / 2 + kShrinkVertices || (over && mVertexRoom > vertices);
		const bool smallerIndices = mIndexRoom > indices + indices / 2 + kShrinkIndices || (over && mIndexRoom > indices);
		if (smallerVertices || smallerIndices) {
			resize(smallerVertices ? vertices : mVertexRoom, smallerIndices ? indices : mIndexRoom);
		}
	}

	void MeshVaoRegistry::streamWait() {
		std::vector<std::shared_ptr<Change>> changes;
		{
			std::lock_guard lock(mMutex);
			changes = mOnTheirWay;
		}
		for (const auto& change : changes) {
			int waiting = Change::kWaiting;
			if (change->state.compare_exchange_strong(waiting, Change::kRunning)) {
				makeReady(*change);
				change->state = Change::kWritten;
				continue;
			}
			while (change->state.load() != Change::kWritten) {
				std::this_thread::yield();
			}
		}
	}

	std::vector<std::pair<uint32_t, uint32_t>> MeshVaoRegistry::takeChanged() {
		std::lock_guard lock(mMutex);
		std::vector<std::pair<uint32_t, uint32_t>> out;
		out.swap(mChanged);
		seal();
		return out;
	}

	void MeshVaoRegistry::seal() {
		mSealed = true;
		mSealedMoves = mMoves.size();
		mSealedFrom = mMovedFrom.size();
		mSealedCount = mMeshTable.size();
		mDrawnBefore.clear();
		std::copy(std::begin(mStreams), std::end(mStreams), mBoundStreams.begin());
		mBoundIndices = mIndexBuffer;
	}

	GpuMesh MeshVaoRegistry::drawnEntry(const size_t id) {
		std::lock_guard lock(mMutex);
		if (id >= mSealedCount) {
			return {};
		}
		const auto before = mDrawnBefore.find(static_cast<uint32_t>(id));
		return before != mDrawnBefore.end() ? before->second : mMeshTable[id];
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
		status.capacityBytes = mVertexRoom * kVertexBytes + mIndexRoom * kIndexBytes;
		status.plannedBytes = mPlannedVertices * kVertexBytes + mPlannedIndices * kIndexBytes;
		status.wholeBytes = mWholeVertices * kVertexBytes + mWholeIndices * kIndexBytes;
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
		for (const auto& change : mOnTheirWay) {
			status.streamedBytes += change->bytes;
		}
		for (const auto& piece : mRetired) {
			status.retiredBytes += piece.vertices * kVertexBytes + uint64_t{ piece.indices } * kIndexBytes;
		}
		status.freeBytes = mFreeVertices.free() * kVertexBytes + mFreeIndices.free() * kIndexBytes;
		status.largestFreeBytes = mFreeVertices.largest() * kVertexBytes + mFreeIndices.largest() * kIndexBytes;
		status.freePieces = mFreeVertices.pieces() + mFreeIndices.pieces();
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
		status.onTheirWay = mOnTheirWay.size();
		status.sentBytes = mSentBytes;
		status.movedBytes = mMovedBytes;
		status.resized = mResized;
		status.clearings = mClearings;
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

	void MeshVaoRegistry::writeIndices(const size_t first, const uint32_t* indices, const size_t count) const {
		if (count == 0 || !mIndexBuffer) {
			return;
		}
		Engine::instance()->rhi()->updateBuffer(mIndexBuffer, first * sizeof(uint32_t), count * sizeof(uint32_t), indices);
	}

	void MeshVaoRegistry::bindVertexBuffers(const Render::CommandListHandle cmd) const {
		auto* rhi = Engine::instance()->rhi();
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			rhi->cmdBindVertexBuffer(cmd, stream, mBoundStreams[stream], 0);
		}
	}
}
