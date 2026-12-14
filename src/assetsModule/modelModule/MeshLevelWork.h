#pragma once
#include <atomic>
#include <memory>
#include <vector>

#include "Mesh.h"
#include "MeshPool.h"
#include "MeshStreamingPlan.h"

namespace SFE {
	// A streamed chain's finer levels made ready off the device's thread (MeshVaoRegistry's): the rest of the vertices its
	// finer level takes, put in level order and in the streams, and its levels' indices read in it (MeshStreaming's
	// levelOrder and remap), from the mesh the CPU keeps -- written where the pool's growth of its piece lies, after what
	// it holds. The change is made on the first frame after (takeWritten), so what was written is on the device before
	// anything reads it.
	class MeshLevelWork {
	public:
		struct Change {
			// Taken by whoever runs it first: a worker, or a thread waiting for it (wait).
			enum State : int { kWaiting, kRunning, kWritten };
			std::atomic<int> state{ kWaiting };
			uint32_t chain = 0; // the caller's
			Mesh<Vertex3D>* mesh = nullptr;
			uint32_t levels = 1;
			uint32_t from = 0; // the level held as it began (`levels`: none)
			uint32_t to = 0;
			uint64_t bytes = 0; // what it writes
			std::shared_ptr<MeshPool::Growth> growth;
		};

		// A chain's level's indices: the full mesh's, or a coarser level's.
		static const std::vector<uint32_t>& levelIndices(const Mesh<Vertex3D>& mesh, uint32_t level);
		// Its vertices in level order (MeshStreaming::levelOrder).
		static MeshStreaming::LevelOrder levelOrder(const Mesh<Vertex3D>& mesh);

		explicit MeshLevelWork(MeshPool& pool) : mPool(pool) {}
		// Begun, its growth taken; given to the workers with the rest of the frame's (send). The caller's lock.
		void begin(std::shared_ptr<Change> change);
		// Those begun since given to the workers, a few to a job -- one job each would cost the caller more than the rest of
		// its frame where thousands of small levels are asked at once --, or made ready here where none can be asked. The
		// caller's lock.
		void send();
		// Those made ready, taken out in the order they were begun. The caller's lock.
		std::vector<std::shared_ptr<Change>> takeWritten();
		const std::vector<std::shared_ptr<Change>>& onTheirWay() const { return mOnTheirWay; }
		// It made ready here where no worker took it yet, else waited for. Any thread, the caller's lock not held.
		void wait(Change& change);

	private:
		void makeReady(Change& change);

		MeshPool& mPool;
		std::vector<std::shared_ptr<Change>> mOnTheirWay;
		std::vector<std::shared_ptr<Change>> mToSend;
	};
}
