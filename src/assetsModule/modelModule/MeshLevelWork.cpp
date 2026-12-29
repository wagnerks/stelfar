#include "MeshLevelWork.h"

#include <thread>

#include "debugModule/Profiler.h"
#include "multithreading/Tasks.h"

namespace SFE {
	const std::vector<uint32_t>& MeshLevelWork::levelIndices(const Mesh<Vertex3D>& mesh, const uint32_t level) {
		return level == 0 ? mesh.indices : mesh.lodIndices[level - 1];
	}

	MeshStreaming::LevelOrder MeshLevelWork::levelOrder(const Mesh<Vertex3D>& mesh) {
		std::vector<const std::vector<uint32_t>*> levels{ &mesh.indices };
		for (const auto& level : mesh.lodIndices) {
			levels.push_back(&level);
		}
		return MeshStreaming::levelOrder(levels, mesh.vertices.size());
	}

	namespace {
		// What one job makes ready at most: a few small levels together, a large one alone.
		constexpr uint64_t kJobBytes = 1u << 20;
		constexpr size_t kJobChanges = 64;
	}

	void MeshLevelWork::begin(std::shared_ptr<Change> change) {
		mOnTheirWay.push_back(change);
		mToSend.push_back(std::move(change));
	}

	void MeshLevelWork::send() {
		for (size_t first = 0; first < mToSend.size();) {
			size_t end = first;
			uint64_t bytes = 0;
			while (end < mToSend.size() && end - first < kJobChanges && (end == first || bytes + mToSend[end]->bytes <= kJobBytes)) {
				bytes += mToSend[end]->bytes;
				++end;
			}
			std::vector<std::shared_ptr<Change>> job(mToSend.begin() + static_cast<std::ptrdiff_t>(first), mToSend.begin() + static_cast<std::ptrdiff_t>(end));
			const auto run = [this, job = std::move(job)] {
				for (const auto& change : job) {
					int waiting = Change::kWaiting;
					if (change->state.compare_exchange_strong(waiting, Change::kRunning)) {
						makeReady(*change);
						change->state = Change::kWritten;
					}
				}
			};
			if (!Tasks::run(run, Tasks::Priority::Normal, "Mesh levels made ready").valid()) {
				run();
			}
			first = end;
		}
		mToSend.clear();
	}

	std::vector<std::shared_ptr<MeshLevelWork::Change>> MeshLevelWork::takeWritten() {
		std::vector<std::shared_ptr<Change>> written;
		std::erase_if(mOnTheirWay, [&](const std::shared_ptr<Change>& change) {
			if (change->state.load() != Change::kWritten) {
				return false;
			}
			written.push_back(change);
			return true;
		});
		return written;
	}

	void MeshLevelWork::wait(Change& change) {
		int waiting = Change::kWaiting;
		if (change.state.compare_exchange_strong(waiting, Change::kRunning)) {
			makeReady(change);
			change.state = Change::kWritten;
			return;
		}
		while (change.state.load() != Change::kWritten) {
			std::this_thread::yield();
		}
	}

	void MeshLevelWork::makeReady(Change& change) {
		SFE_PROFILE_ZONE("Mesh level made ready");
		const auto& mesh = *change.mesh;
		const auto meshVertices = mesh.vertices.read();
		const auto order = levelOrder(mesh);
		auto& growth = *change.growth;
		// After what the piece holds: the vertices its finer level adds in level order, and the finer levels' indices after
		// those held, the coarsest of them first.
		std::vector<Vertex3D> vertices;
		vertices.reserve(growth.to.vertices - growth.from.vertices);
		for (uint32_t place = growth.from.vertices; place < growth.to.vertices; ++place) {
			vertices.push_back(meshVertices[order.vertices[place]]);
		}
		std::vector<uint32_t> indices;
		indices.reserve(growth.to.indices - growth.from.indices);
		for (uint32_t level = change.from; level-- > change.to;) {
			MeshStreaming::remap(order, levelIndices(mesh, level), indices);
		}
		mPool.writeGrowth(growth, vertices.data(), vertices.size(), indices.data(), indices.size());
	}
}
