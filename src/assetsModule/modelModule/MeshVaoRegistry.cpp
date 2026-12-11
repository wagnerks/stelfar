#include "MeshVaoRegistry.h"

#include <algorithm>
#include <chrono>
#include <cmath>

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
	}

	const RenderMeshData& MeshVaoRegistry::get(Mesh<Vertex3D>* mesh) {
		assert(mesh);
		return initMesh(mesh);
	}

	const RenderMeshData& MeshVaoRegistry::initMesh(Mesh<Vertex3D>* mesh) {
		assert(mesh);

		std::unique_lock lock(mMutex);
		auto& data = mMeshVAO[mesh];

		if (mesh->vertices.empty() && mesh->indices.empty()) {
			return data;
		}
		if (data.meshId != 0) {
			return data;
		}

		// The shared buffers are written on the device's thread only (Render::DeviceThread): the upload queue and a grow
		// both touch state the frame being recorded reads.
		if (Render::DeviceThread::here()) {
			allocate(mesh, data);
			return data;
		}

		lock.unlock();
		// Queued before the workers stop, it is run before they are gone; once they stop, none is queued.
		Render::DeviceThread::run([mesh]() {
			MeshVaoRegistry::instance()->initMesh(mesh);
		}, "Mesh upload");
		lock.lock();
		return mMeshVAO[mesh];
	}

	void MeshVaoRegistry::initMeshes(const std::vector<Mesh<Vertex3D>*>& meshes) {
		if (Render::DeviceThread::here()) {
			std::unique_lock lock(mMutex);
			// The meshes not uploaded yet, back to back: the buffers grow once for all of them, and their vertices and
			// indices go up as one copy each. Uploaded one by one, a terrain's thousand chunks took seconds.
			std::vector<Mesh<Vertex3D>*> pending;
			size_t vertexEnd = mVertexUsed;
			size_t indexEnd = mIndexUsed;
			for (auto* mesh : meshes) {
				const auto& data = mMeshVAO[mesh];
				if (data.meshId != 0 || (mesh->vertices.empty() && mesh->indices.empty())) {
					continue;
				}
				pending.push_back(mesh);
				vertexEnd += mesh->vertices.size();
				indexEnd += mesh->indices.size();
				for (const auto& level : mesh->lodIndices) {
					indexEnd += level.size();
				}
			}
			if (pending.empty()) {
				return;
			}
			if (vertexEnd <= UINT32_MAX && indexEnd <= UINT32_MAX && (!mStreams[0] || vertexEnd > mVertexCapacity || indexEnd > mIndexCapacity)) {
				size_t vertexCapacity = mVertexCapacity ? mVertexCapacity : kInitialVertices;
				size_t indexCapacity = mIndexCapacity ? mIndexCapacity : kInitialIndices;
				while (vertexCapacity < vertexEnd) {
					vertexCapacity *= 2;
				}
				while (indexCapacity < indexEnd) {
					indexCapacity *= 2;
				}
				grow(vertexCapacity, indexCapacity);
			}
			const uint32_t firstVertex = mVertexUsed;
			const uint32_t firstIndex = mIndexUsed;
			std::vector<Vertex3D> vertices;
			std::vector<unsigned int> indices;
			vertices.reserve(vertexEnd - firstVertex);
			indices.reserve(indexEnd - firstIndex);
			for (auto* mesh : pending) {
				auto& data = mMeshVAO[mesh];
				allocate(mesh, data, false);
				if (data.meshId == 0) {
					break;
				}
				vertices.insert(vertices.end(), mesh->vertices.begin(), mesh->vertices.end());
				indices.insert(indices.end(), mesh->indices.begin(), mesh->indices.end());
				for (const auto& level : mesh->lodIndices) {
					indices.insert(indices.end(), level.begin(), level.end());
				}
			}
			auto* rhi = Engine::instance()->rhi();
			writeVertices(firstVertex, vertices.data(), vertices.size());
			if (!indices.empty()) {
				rhi->updateBuffer(mIndexBuffer, static_cast<size_t>(firstIndex) * sizeof(unsigned int), indices.size() * sizeof(unsigned int), indices.data());
			}
			return;
		}
		Render::DeviceThread::run([&meshes]() {
			MeshVaoRegistry::instance()->initMeshes(meshes);
		}, "Mesh upload");
	}

	void MeshVaoRegistry::reserve(const size_t vertices, const size_t indices) {
		if (!Render::DeviceThread::here()) {
			Render::DeviceThread::run([vertices, indices] { MeshVaoRegistry::instance()->reserve(vertices, indices); }, "Mesh room");
			return;
		}
		std::unique_lock lock(mMutex);
		const size_t vertexEnd = static_cast<size_t>(mVertexUsed) + vertices;
		const size_t indexEnd = static_cast<size_t>(mIndexUsed) + indices;
		if (vertexEnd > UINT32_MAX || indexEnd > UINT32_MAX || (mStreams[0] && vertexEnd <= mVertexCapacity && indexEnd <= mIndexCapacity)) {
			return;
		}
		size_t vertexCapacity = mVertexCapacity ? mVertexCapacity : kInitialVertices;
		size_t indexCapacity = mIndexCapacity ? mIndexCapacity : kInitialIndices;
		while (vertexCapacity < vertexEnd) {
			vertexCapacity *= 2;
		}
		while (indexCapacity < indexEnd) {
			indexCapacity *= 2;
		}
		grow(vertexCapacity, indexCapacity);
	}

	void MeshVaoRegistry::allocate(Mesh<Vertex3D>* mesh, RenderMeshData& data, const bool uploadNow) {
		size_t lodIndices = 0;
		for (const auto& level : mesh->lodIndices) {
			lodIndices += level.size();
		}
		const size_t vertexEnd = static_cast<size_t>(mVertexUsed) + mesh->vertices.size();
		// The coarser levels sit right behind the full one in the same allocation, over the same vertices.
		const size_t indexEnd = static_cast<size_t>(mIndexUsed) + mesh->indices.size() + lodIndices;
		// Offsets are uint32 in RenderMeshData, the mesh table and the draw commands. Past that a mesh is left
		// unuploaded (meshId 0, never drawn) instead of wrapping onto the start of the buffers.
		if (vertexEnd > UINT32_MAX || indexEnd > UINT32_MAX) {
			LogsModule::Logger::LOG_ERROR("MeshVaoRegistry: shared buffers are full (%zu vertices, %zu indices), mesh not uploaded", vertexEnd, indexEnd);
			return;
		}
		if (!mStreams[0] || vertexEnd > mVertexCapacity || indexEnd > mIndexCapacity) {
			size_t vertexCapacity = mVertexCapacity ? mVertexCapacity : kInitialVertices;
			size_t indexCapacity = mIndexCapacity ? mIndexCapacity : kInitialIndices;
			while (vertexCapacity < vertexEnd) {
				vertexCapacity *= 2;
			}
			while (indexCapacity < indexEnd) {
				indexCapacity *= 2;
			}
			grow(vertexCapacity, indexCapacity);
		}

		data.meshId = mNextMeshId++;
		data.firstVertex = mVertexUsed;
		data.firstIndex = mIndexUsed;
		data.vertexCount = static_cast<uint32_t>(mesh->vertices.size());
		data.indexCount = static_cast<uint32_t>(mesh->indices.size());
		data.lodCount = 1u + static_cast<uint32_t>(mesh->lodIndices.size());
		data.oneSided = mesh->oneSided;
		// The loader fills a vertex's bones from the first slot on (a rigid part under a bone takes the first alone).
		data.skinned = std::any_of(mesh->vertices.begin(), mesh->vertices.end(), [](const Vertex3D& v) { return v.boneIDs[0] >= 0; });
		mVertexUsed = static_cast<uint32_t>(vertexEnd);
		mIndexUsed = static_cast<uint32_t>(indexEnd);
		if (uploadNow) {
			upload(mesh, data);
		}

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
		mMeshTable.push_back(entry);

		// One id per level, consecutive, so a caller holding the full detail id reaches the rest by adding to
		// it. Bounds and skinning are the mesh's own and do not change with the level.
		uint32_t levelFirstIndex = data.firstIndex + data.indexCount;
		for (size_t level = 0; level < mesh->lodIndices.size(); ++level) {
			GpuMesh coarse = entry;
			coarse.firstIndex = levelFirstIndex;
			coarse.indexCount = static_cast<uint32_t>(mesh->lodIndices[level].size());
			coarse.lodIndex = static_cast<uint32_t>(level) + 1u;
			levelFirstIndex += coarse.indexCount;
			mMeshTable.push_back(coarse);
			++mNextMeshId;
		}
	}

	std::vector<GpuMesh> MeshVaoRegistry::meshTable(const size_t first) {
		std::lock_guard lock(mMutex);
		if (first >= mMeshTable.size()) {
			return {};
		}
		return { mMeshTable.begin() + static_cast<std::ptrdiff_t>(first), mMeshTable.end() };
	}

	GpuMesh MeshVaoRegistry::meshEntry(const size_t id) {
		std::lock_guard lock(mMutex);
		return id < mMeshTable.size() ? mMeshTable[id] : GpuMesh{};
	}

	size_t MeshVaoRegistry::meshCount() {
		std::lock_guard lock(mMutex);
		return mMeshTable.size();
	}

	void MeshVaoRegistry::grow(const size_t vertexCapacity, const size_t indexCapacity) {
		auto* rhi = Engine::instance()->rhi();
		const auto retire = [rhi](const Render::BufferHandle buffer) {
			if (!buffer) {
				return;
			}
			// Frames already recorded may still draw from it; the RHI keeps it until they have finished.
			rhi->destroyBuffer(buffer);
		};
		for (const auto stream : mStreams) {
			retire(stream);
		}
		retire(mIndexBuffer);

		const size_t strides[VertexStreams::kCount] = { sizeof(VertexStreams::Place), sizeof(VertexStreams::Surface), sizeof(VertexStreams::Skin) };
		const char* names[VertexStreams::kCount] = { "MeshVaoRegistry places", "MeshVaoRegistry surfaces", "MeshVaoRegistry skins" };
		for (uint32_t stream = 0; stream < VertexStreams::kCount; ++stream) {
			Render::BufferDesc vboDesc;
			vboDesc.usage = Render::BufferUsage::Vertex;
			vboDesc.cpuAccess = Render::CpuAccess::None;
			vboDesc.size = vertexCapacity * strides[stream];
			vboDesc.debugName = names[stream];
			mStreams[stream] = rhi->createBuffer(vboDesc);
		}

		Render::BufferDesc eboDesc;
		eboDesc.usage = Render::BufferUsage::Index;
		eboDesc.cpuAccess = Render::CpuAccess::None;
		eboDesc.size = indexCapacity * sizeof(unsigned int);
		eboDesc.debugName = "MeshVaoRegistry shared EBO";
		mIndexBuffer = rhi->createBuffer(eboDesc);

		mVertexCapacity = vertexCapacity;
		mIndexCapacity = indexCapacity;

		// Offsets stay where they were, so every copy of a RenderMeshData stays valid. The meshes go up in the order they
		// lie, a chunk at a time: one by one, the terrain's thousand chunks and everything else made a grow late in a run --
		// a model read again while the game runs -- take half a minute.
		std::vector<std::pair<const Mesh<Vertex3D>*, const RenderMeshData*>> placed;
		placed.reserve(mMeshVAO.size());
		for (const auto& [mesh, data] : mMeshVAO) {
			if (data.meshId != 0) {
				placed.emplace_back(mesh, &data);
			}
		}
		constexpr size_t kChunkBytes = size_t{ 64 } << 20;
		const auto copyUp = [rhi](const Render::BufferHandle buffer, auto& chunk, size_t& start) {
			using Element = typename std::decay_t<decltype(chunk)>::value_type;
			if (!chunk.empty()) {
				rhi->updateBuffer(buffer, start * sizeof(Element), chunk.size() * sizeof(Element), chunk.data());
				chunk.clear();
			}
		};
		std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.second->firstVertex < b.second->firstVertex; });
		std::vector<Vertex3D> vertices;
		size_t vertexStart = 0;
		for (const auto& [mesh, data] : placed) {
			if (mesh->vertices.empty()) {
				continue;
			}
			if (vertices.empty() || data->firstVertex != vertexStart + vertices.size()
				|| (vertices.size() + mesh->vertices.size()) * sizeof(Vertex3D) > kChunkBytes) {
				writeVertices(vertexStart, vertices.data(), vertices.size());
				vertices.clear();
				vertexStart = data->firstVertex;
			}
			vertices.insert(vertices.end(), mesh->vertices.begin(), mesh->vertices.end());
		}
		writeVertices(vertexStart, vertices.data(), vertices.size());
		// Each mesh's indices, and its levels of detail after them.
		std::sort(placed.begin(), placed.end(), [](const auto& a, const auto& b) { return a.second->firstIndex < b.second->firstIndex; });
		std::vector<unsigned int> indices;
		size_t indexStart = 0;
		for (const auto& [mesh, data] : placed) {
			size_t count = mesh->indices.size();
			for (const auto& level : mesh->lodIndices) {
				count += level.size();
			}
			if (count == 0) {
				continue;
			}
			if (indices.empty() || data->firstIndex != indexStart + indices.size()
				|| (indices.size() + count) * sizeof(unsigned int) > kChunkBytes) {
				copyUp(mIndexBuffer, indices, indexStart);
				indexStart = data->firstIndex;
			}
			indices.insert(indices.end(), mesh->indices.begin(), mesh->indices.end());
			for (const auto& level : mesh->lodIndices) {
				indices.insert(indices.end(), level.begin(), level.end());
			}
		}
		copyUp(mIndexBuffer, indices, indexStart);
	}

	void MeshVaoRegistry::upload(const Mesh<Vertex3D>* mesh, const RenderMeshData& data) const {
		auto* rhi = Engine::instance()->rhi();
		writeVertices(data.firstVertex, mesh->vertices.data(), mesh->vertices.size());
		if (!mesh->indices.empty()) {
			rhi->updateBuffer(mIndexBuffer, static_cast<size_t>(data.firstIndex) * sizeof(unsigned int),
				mesh->indices.size() * sizeof(unsigned int), mesh->indices.data());
		}
		size_t offset = static_cast<size_t>(data.firstIndex) + mesh->indices.size();
		for (const auto& level : mesh->lodIndices) {
			rhi->updateBuffer(mIndexBuffer, offset * sizeof(unsigned int),
				level.size() * sizeof(unsigned int), level.data());
			offset += level.size();
		}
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
			rhi->cmdBindVertexBuffer(cmd, stream, mStreams[stream], 0);
		}
	}
}
