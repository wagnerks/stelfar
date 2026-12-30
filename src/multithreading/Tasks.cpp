#include "Tasks.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#if defined(_MSC_VER)
#include <intrin.h>
#endif

#include "core/WorldGuard.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "multithreading/ThreadRank.h"

namespace SFE::Tasks {
	namespace {
		inline void pause() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
			_mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
			__builtin_ia32_pause();
#else
			std::this_thread::yield();
#endif
		}

		// How long a thread waiting for a few pieces of work spins on them before it yields or sleeps (parallelFor).
		constexpr unsigned kSpins = 1024;
		// How long an idle thread looks for work before it sleeps: some tens of microseconds, so a frame's bursts of
		// tasks find the workers awake and a quiet stretch costs no core. Looking is watching the count of tasks put
		// (Scheduler::mPosted), one word: the queues themselves, each worker's and each priority's, are gone through
		// only when it moves, or once in kLookAgain (a steal that lost to another thief may have left one behind).
		using Clock = std::chrono::steady_clock;
		constexpr auto kSpinFor = std::chrono::microseconds(30);
		constexpr auto kLookAgain = std::chrono::microseconds(5);
		// How many idle workers look at once; the rest sleep at once, each task put waking one. Every one looking holds a
		// core, so all of them looking after each burst of tasks held half the machine with nothing to do.
		constexpr uint32_t kMostLooking = 2;
		// How deep a waiting thread runs other tasks inside each other's waits before it only waits.
		constexpr int kMostNested = 32;
	}

	namespace Detail {
		// Puts a task on the list of another it waits for; kept in the waiting task.
		struct Edge {
			Node* waiting = nullptr;
			Edge* next = nullptr;
		};

		// A task. Nodes are never freed, only given back to the pool and made again: a handle can outlive the workers
		// (a static one, a test's engine gone), and asks a node that is still there whether it is over.
		struct alignas(64) Node {
			Work work;
			const char* label = "Task";
			std::atomic<uint32_t> refs{ 0 };        // the scheduler's until it is over, and one for each handle
			std::atomic<uint32_t> blockers{ 0 };    // what it waits for before it may start, and 1 while it is made
			std::atomic<uint32_t> done{ 0 };
			std::atomic<uint32_t> sleepers{ 0 };    // threads blocked till it is over
			std::atomic<Edge*> followers{ nullptr }; // what waits for it; kClosed once it is over
			std::atomic<Node*> next{ nullptr };      // in a thread's queue
			std::atomic<uint32_t> freeNext{ 0 };     // in the pool's free list
			uint32_t index = 0;
			Priority priority = Priority::Normal;
			bool counted = false; // a worker's task (waitIdle waits for it), not one for a thread of the engine's
			int8_t from = -1;     // a thread's task: the engine's thread (Thread) that queued it of its own, -1 a task's
			Edge edges[4];        // for its first four `after`
			std::unique_ptr<Edge[]> moreEdges;
		};

		Edge* const kClosed = reinterpret_cast<Edge*>(uintptr_t{ 1 });

		// Nodes in blocks never freed; a free list of indices with a tag, so a node taken and given back between a
		// thread's read of the head and its swap does not fool the swap (ABA).
		class NodePool {
		public:
			Node* take() {
				uint64_t head = mFree.load(std::memory_order_acquire);
				for (;;) {
					const uint32_t index = static_cast<uint32_t>(head);
					if (index == kNone) {
						return grow();
					}
					Node* node = at(index);
					const uint32_t next = node->freeNext.load(std::memory_order_relaxed);
					if (mFree.compare_exchange_weak(head, pack(next, tag(head) + 1), std::memory_order_acq_rel, std::memory_order_acquire)) {
						return node;
					}
				}
			}

			void give(Node* node) {
				uint64_t head = mFree.load(std::memory_order_relaxed);
				do {
					node->freeNext.store(static_cast<uint32_t>(head), std::memory_order_relaxed);
				} while (!mFree.compare_exchange_weak(head, pack(node->index, tag(head) + 1), std::memory_order_release, std::memory_order_relaxed));
			}

		private:
			static constexpr uint32_t kNone = UINT32_MAX;
			static constexpr uint32_t kBlockBits = 10;
			static constexpr uint32_t kBlockSize = 1u << kBlockBits;
			static constexpr uint32_t kMostBlocks = 4096;

			static uint64_t pack(uint32_t index, uint32_t tag) { return (static_cast<uint64_t>(tag) << 32) | index; }
			static uint32_t tag(uint64_t head) { return static_cast<uint32_t>(head >> 32); }

			Node* at(uint32_t index) const {
				return mBlocks[index >> kBlockBits].load(std::memory_order_acquire) + (index & (kBlockSize - 1));
			}

			// A block more: its first node for the caller, the rest onto the free list in one swap.
			Node* grow() {
				const uint32_t block = mBlockCount.fetch_add(1, std::memory_order_relaxed);
				if (block >= kMostBlocks) {
					LogsModule::Logger::LOG_FATAL(false, "Tasks: more than %u tasks at once", kMostBlocks * kBlockSize);
					std::terminate();
				}
				Node* nodes = new Node[kBlockSize];
				for (uint32_t i = 0; i < kBlockSize; ++i) {
					nodes[i].index = block * kBlockSize + i;
				}
				for (uint32_t i = 1; i + 1 < kBlockSize; ++i) {
					nodes[i].freeNext.store(nodes[i + 1].index, std::memory_order_relaxed);
				}
				mBlocks[block].store(nodes, std::memory_order_release);
				Node& last = nodes[kBlockSize - 1];
				uint64_t head = mFree.load(std::memory_order_relaxed);
				do {
					last.freeNext.store(static_cast<uint32_t>(head), std::memory_order_relaxed);
				} while (!mFree.compare_exchange_weak(head, pack(nodes[1].index, tag(head) + 1), std::memory_order_release, std::memory_order_relaxed));
				return &nodes[0];
			}

			std::atomic<Node*> mBlocks[kMostBlocks]{};
			std::atomic<uint32_t> mBlockCount{ 0 };
			std::atomic<uint64_t> mFree{ pack(kNone, 0) };
		};

		NodePool& pool() {
			static NodePool* nodes = new NodePool(); // never destroyed: handles may outlive any order of statics
			return *nodes;
		}

		void retain(Node* node) {
			node->refs.fetch_add(1, std::memory_order_relaxed);
		}

		void release(Node* node) {
			if (node->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
				node->moreEdges.reset();
				pool().give(node);
			}
		}

		// A worker's own tasks: it puts and takes at the bottom, others take from the top (Chase-Lev, as Le, Pop, Cohen
		// and Zappa Nardelli wrote it for C11). Grows; a ring outgrown is kept till the deque goes, as a thief may still
		// be reading it. What is put is handed over by the bottom: every store of it is a release, so whichever of them a
		// thief reads, it sees the tasks under it whole (theirs is a release fence before a relaxed store, which comes to the
		// same and which the thread sanitizer cannot see).
		class Deque {
		public:
			Deque() { mRing.store(addRing(256), std::memory_order_relaxed); }

			void push(Node* node) {
				const int64_t bottom = mBottom.load(std::memory_order_relaxed);
				const int64_t top = mTop.load(std::memory_order_acquire);
				Ring* ring = mRing.load(std::memory_order_relaxed);
				if (bottom - top > ring->mask) {
					ring = grow(ring, top, bottom);
				}
				ring->at(bottom).store(node, std::memory_order_relaxed);
				mBottom.store(bottom + 1, std::memory_order_release);
			}

			Node* take() {
				const int64_t bottom = mBottom.load(std::memory_order_relaxed) - 1;
				Ring* ring = mRing.load(std::memory_order_relaxed);
				mBottom.store(bottom, std::memory_order_release);
				std::atomic_thread_fence(std::memory_order_seq_cst);
				int64_t top = mTop.load(std::memory_order_relaxed);
				if (top > bottom) {
					mBottom.store(bottom + 1, std::memory_order_release);
					return nullptr;
				}
				Node* node = ring->at(bottom).load(std::memory_order_relaxed);
				if (top == bottom) {
					if (!mTop.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
						node = nullptr;
					}
					mBottom.store(bottom + 1, std::memory_order_release);
				}
				return node;
			}

			// Any thread. `lost`: another took it first, so there may be more.
			Node* steal(bool& lost) {
				int64_t top = mTop.load(std::memory_order_acquire);
				std::atomic_thread_fence(std::memory_order_seq_cst);
				const int64_t bottom = mBottom.load(std::memory_order_acquire);
				if (top >= bottom) {
					return nullptr;
				}
				Ring* ring = mRing.load(std::memory_order_acquire);
				Node* node = ring->at(top).load(std::memory_order_relaxed);
				if (!mTop.compare_exchange_strong(top, top + 1, std::memory_order_seq_cst, std::memory_order_relaxed)) {
					lost = true;
					return nullptr;
				}
				return node;
			}

		private:
			struct Ring {
				explicit Ring(int64_t size) : mask(size - 1), slots(new std::atomic<Node*>[static_cast<size_t>(size)]) {}
				std::atomic<Node*>& at(int64_t i) { return slots[static_cast<size_t>(i & mask)]; }
				int64_t mask;
				std::unique_ptr<std::atomic<Node*>[]> slots;
			};

			Ring* addRing(int64_t size) {
				mRings.push_back(std::make_unique<Ring>(size));
				return mRings.back().get();
			}

			Ring* grow(Ring* ring, int64_t top, int64_t bottom) {
				Ring* bigger = addRing((ring->mask + 1) * 2);
				for (int64_t i = top; i < bottom; ++i) {
					bigger->at(i).store(ring->at(i).load(std::memory_order_relaxed), std::memory_order_relaxed);
				}
				mRing.store(bigger, std::memory_order_release);
				return bigger;
			}

			alignas(64) std::atomic<int64_t> mTop{ 0 };
			alignas(64) std::atomic<int64_t> mBottom{ 0 };
			std::atomic<Ring*> mRing{ nullptr };
			std::vector<std::unique_ptr<Ring>> mRings; // the owner's
		};

		// Tasks made on threads that are not workers, any number putting and taking (Vyukov's bounded ring).
		class SharedQueue {
		public:
			SharedQueue() : mCells(new Cell[kSize]) {
				for (uint64_t i = 0; i < kSize; ++i) {
					mCells[i].sequence.store(i, std::memory_order_relaxed);
				}
			}

			// False when full.
			bool push(Node* node) {
				uint64_t pos = mEnqueue.load(std::memory_order_relaxed);
				for (;;) {
					Cell& cell = mCells[pos & kMask];
					const uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
					const auto diff = static_cast<int64_t>(sequence - pos);
					if (diff == 0) {
						if (mEnqueue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
							cell.node = node;
							cell.sequence.store(pos + 1, std::memory_order_release);
							return true;
						}
					}
					else if (diff < 0) {
						return false;
					}
					else {
						pos = mEnqueue.load(std::memory_order_relaxed);
					}
				}
			}

			Node* pop() {
				uint64_t pos = mDequeue.load(std::memory_order_relaxed);
				for (;;) {
					Cell& cell = mCells[pos & kMask];
					const uint64_t sequence = cell.sequence.load(std::memory_order_acquire);
					const auto diff = static_cast<int64_t>(sequence - (pos + 1));
					if (diff == 0) {
						if (mDequeue.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) {
							Node* node = cell.node;
							cell.sequence.store(pos + kSize, std::memory_order_release);
							return node;
						}
					}
					else if (diff < 0) {
						return nullptr;
					}
					else {
						pos = mDequeue.load(std::memory_order_relaxed);
					}
				}
			}

		private:
			static constexpr uint64_t kSize = 1u << 14;
			static constexpr uint64_t kMask = kSize - 1;
			struct Cell {
				std::atomic<uint64_t> sequence;
				Node* node = nullptr;
			};
			std::unique_ptr<Cell[]> mCells;
			alignas(64) std::atomic<uint64_t> mEnqueue{ 0 };
			alignas(64) std::atomic<uint64_t> mDequeue{ 0 };
		};

		// One thread's tasks, any thread putting, only that one taking (Vyukov's intrusive queue, on Node::next).
		class ThreadQueue {
		public:
			ThreadQueue() : mHead(&mStub), mTail(&mStub) {}

			void push(Node* node) {
				node->next.store(nullptr, std::memory_order_relaxed);
				Node* previous = mHead.exchange(node, std::memory_order_acq_rel);
				previous->next.store(node, std::memory_order_release);
			}

			Node* pop() {
				Node* tail = mTail;
				Node* next = tail->next.load(std::memory_order_acquire);
				if (tail == &mStub) {
					if (!next) {
						return nullptr;
					}
					mTail = next;
					tail = next;
					next = next->next.load(std::memory_order_acquire);
				}
				if (next) {
					mTail = next;
					return tail;
				}
				if (tail != mHead.load(std::memory_order_acquire)) {
					return nullptr; // a push half done: taken on the next pump
				}
				push(&mStub);
				next = tail->next.load(std::memory_order_acquire);
				if (next) {
					mTail = next;
					return tail;
				}
				return nullptr;
			}

			std::atomic<std::thread::id> owner{};
			// Counted up as each task is put (and by wake()), so its thread may sleep on it (serve) while it has none.
			std::atomic<uint32_t> posted{ 0 };
			std::atomic<bool> asleep{ false };
			// Taken out while its thread was inside a task of its own and kept for after it, in the order taken
			// (Scheduler::pump): the taking thread's.
			std::deque<Node*> held;

			// Its thread told of what was put since it last looked: woken if it sleeps for it.
			void tell() {
				posted.fetch_add(1, std::memory_order_seq_cst);
				if (asleep.load(std::memory_order_seq_cst)) {
					posted.notify_all();
				}
			}

		private:
			Node mStub;
			std::atomic<Node*> mHead;
			Node* mTail; // the taking thread's
		};

		// The engine's threads' queues (Thread): they and what is put in them outlive a set of workers stopped and started
		// again (a test's, or an engine's after another), as the thread serving one (Tasks::serve) does. Never destroyed.
		ThreadQueue& threadQueue(const Thread thread) {
			static ThreadQueue* queues = new ThreadQueue[kThreads];
			return queues[static_cast<size_t>(thread)];
		}
	}

	using Detail::Node;

	namespace {
		class Scheduler;

		struct Worker {
			Detail::Deque deques[kPriorities];
			std::thread thread;
			uint32_t index = 0;
			uint32_t random = 0;
		};

		// What the calling thread is to the workers.
		thread_local Worker* tWorker = nullptr;
		thread_local Scheduler* tWorkerOf = nullptr;
		thread_local int tThread = -1;                     // which Thread, if any
		thread_local bool tInTask = false;
		thread_local Priority tPriority = Priority::High;  // the running task's
		thread_local int tNested = 0;
		thread_local int tOwnDepth = 0;                    // how many of its own queue's tasks this thread is inside
		thread_local uint32_t tRandom = 0;                 // where a thread that is no worker starts taking from others

		uint32_t nextRandom(uint32_t& state) {
			state ^= state << 13;
			state ^= state >> 17;
			state ^= state << 5;
			return state;
		}

		class Scheduler {
		public:
			explicit Scheduler(unsigned count) : mCount((std::max)(1u, count)) {
				// Background work never takes the last quarter of the workers (one at least, but where there is one only).
				const unsigned reserved = mCount > 1 ? (std::max)(1u, mCount / 4) : 0u;
				mBackgroundMost = mCount - reserved;
				mWorkers = std::make_unique<Worker[]>(mCount);
				for (unsigned i = 0; i < mCount; ++i) {
					Worker& worker = mWorkers[i];
					worker.index = i;
					worker.random = 0x9E3779B9u * (i + 1);
					worker.thread = std::thread([this, &worker] { workerMain(worker); });
				}
			}

			~Scheduler() {
				stop();
			}

			unsigned count() const { return mCount; }
			bool stopping() const { return mStopping.load(std::memory_order_acquire); }
			bool idle() const { return mPending.load(std::memory_order_acquire) == 0; }

			Handle make(Work&& work, std::span<const Handle> after, Priority priority, const char* label) {
				if (stopping()) {
					return {};
				}
				Node* node = Detail::pool().take();
				prepare(node, std::move(work), priority, label, true);
				node->refs.store(2, std::memory_order_relaxed); // ours and the handle's
				node->blockers.store(static_cast<uint32_t>(after.size()) + 1, std::memory_order_relaxed);
				mPending.fetch_add(1, std::memory_order_relaxed);
				if (after.size() > std::size(node->edges)) {
					node->moreEdges = std::make_unique<Detail::Edge[]>(after.size() - std::size(node->edges));
				}
				for (size_t i = 0; i < after.size(); ++i) {
					Node* before = Detail::Access::node(after[i]);
					if (!before || !follow(before, i < std::size(node->edges) ? node->edges[i] : node->moreEdges[i - std::size(node->edges)], node)) {
						node->blockers.fetch_sub(1, std::memory_order_relaxed);
					}
				}
				unblock(node);
				return Detail::Access::handle(node);
			}

			Handle makeFor(Thread thread, Work&& work, const char* label) {
				if (stopping()) {
					return {};
				}
				Node* node = Detail::pool().take();
				prepare(node, std::move(work), Priority::High, label, false);
				// An engine thread running a worker's task while it waits (runNested) queues as the worker would: the
				// task may be one the thread it queues for waits on.
				node->from = static_cast<int8_t>(tNested == 0 ? tThread : -1);
				node->refs.store(2, std::memory_order_relaxed);
				node->blockers.store(0, std::memory_order_relaxed);
				auto& queue = Detail::threadQueue(thread);
				queue.push(node);
				queue.tell();
				return Detail::Access::handle(node);
			}

			// A thread's queue run. What another of the engine's threads queued for it runs whole, after what this thread
			// is in: one taken while it is inside a task of its own queue (a wait there pumps) is held till that is over,
			// then run first, in the order taken. Else the main thread's "begin the next frame" (Engine::update), queued
			// while the device's thread recorded a frame (RenderSystem's overlap), ran inside that frame when its draws
			// recorded in parts were waited for, the GPU's frame slot waited for and begun again halfway through the
			// frame's commands: now and then a frame came out with the ground unshaded, black. What a worker's task queued
			// runs there at once, on whichever thread that task ran (a waiting engine thread helps with them): it may be
			// one this thread waits for (a texture's upload asked of the device by a load the device's thread waits on).
			size_t pump(Thread thread) {
				auto& queue = Detail::threadQueue(thread);
				size_t ran = 0;
				for (;;) {
					Node* node = nullptr;
					if (tOwnDepth == 0 && !queue.held.empty()) {
						node = queue.held.front();
						queue.held.pop_front();
					}
					else if (!(node = queue.pop())) {
						break;
					}
					else if (tOwnDepth > 0 && node->from >= 0 && node->from != static_cast<int8_t>(thread)) {
						queue.held.push_back(node);
						continue;
					}
					++tOwnDepth;
					execute(node);
					--tOwnDepth;
					++ran;
				}
				return ran;
			}


			// Till `node` is over, running others meanwhile.
			void waitFor(Node* node) {
				const bool ownThread = tThread >= 0;
				// A thread of the engine's own drives frames: a long task taken up there would hold one up.
				const Priority lowest = ownThread ? Priority::High : node->priority;
				Worker* self = tWorkerOf == this ? tWorker : nullptr;
				// Looked through the queues again only when a task is put (or now and then), between that the count of
				// them watched: going through every worker's queue is far dearer than the wait it would shorten.
				bool look = true;
				uint32_t posted = 0;
				unsigned polls = 0;
				auto since = Clock::now(), looked = since;
				while (!node->done.load(std::memory_order_acquire)) {
					if (ownThread && pump(static_cast<Thread>(tThread)) > 0) {
						since = Clock::now();
						continue;
					}
					if (look) {
						look = false;
						posted = mPosted.load(std::memory_order_acquire);
						if (Node* other = helpWith(self, lowest)) {
							runNested(other);
							look = true;
							since = Clock::now();
							continue;
						}
					}
					pause();
					if (const uint32_t now = mPosted.load(std::memory_order_acquire); now != posted) {
						look = true;
						continue;
					}
					if (++polls % 16 != 0) {
						continue;
					}
					const auto now = Clock::now();
					if (now - looked > kLookAgain) {
						look = true;
						looked = now;
					}
					if (now - since < kSpinFor) {
						continue;
					}
					since = now;
					look = true;
					if (ownThread) {
						// It has a queue to run as soon as something comes: it never sleeps on the task alone.
						std::this_thread::yield();
						continue;
					}
					// Asleep till the task is over or one comes that this thread may run: counted as waiting first, then
					// looked for once more, so a task made in between either finds it counted (and wakes it) or is found.
					const uint32_t seen = mWakeWaiting.load(std::memory_order_acquire);
					node->sleepers.fetch_add(1, std::memory_order_seq_cst);
					mWaiting.fetch_add(1, std::memory_order_seq_cst);
					std::atomic_thread_fence(std::memory_order_seq_cst);
					Node* other = nullptr;
					if (!node->done.load(std::memory_order_seq_cst)) {
						other = helpWith(self, lowest);
						if (!other) {
							mWakeWaiting.wait(seen, std::memory_order_acquire);
						}
					}
					mWaiting.fetch_sub(1, std::memory_order_relaxed);
					node->sleepers.fetch_sub(1, std::memory_order_relaxed);
					if (other) {
						runNested(other);
					}
					since = Clock::now();
				}
			}

			void stop() {
				if (mStopped) {
					return;
				}
				mStopped = true;
				mStopping.store(true, std::memory_order_release);
				wakeAll();
				// A worker may wait for a task queued for the main thread before the stop: run those while they finish.
				const bool runMain = drainsMain();
				while (!idle()) {
					if (!runMain || pump(Thread::Main) == 0) {
						std::this_thread::yield();
					}
				}
				wakeAll();
				for (unsigned i = 0; i < mCount; ++i) {
					if (mWorkers[i].thread.joinable()) {
						mWorkers[i].thread.join();
					}
				}
				if (runMain) {
					pump(Thread::Main);
				}
			}

		private:
			static void prepare(Node* node, Work&& work, Priority priority, const char* label, bool counted) {
				node->work = std::move(work);
				node->label = label ? label : "Task";
				node->priority = priority;
				node->counted = counted;
				node->from = -1;
				node->done.store(0, std::memory_order_relaxed);
				node->sleepers.store(0, std::memory_order_relaxed);
				node->followers.store(nullptr, std::memory_order_relaxed);
				node->next.store(nullptr, std::memory_order_relaxed);
			}

			// The main thread's queue is run by its owner, or by whoever stops the workers when no thread has it.
			bool drainsMain() {
				const auto owner = Detail::threadQueue(Thread::Main).owner.load(std::memory_order_acquire);
				return owner == std::thread::id{} || owner == std::this_thread::get_id();
			}

			// Puts `waiting` on `before`'s followers; false if `before` is over already.
			static bool follow(Node* before, Detail::Edge& edge, Node* waiting) {
				edge.waiting = waiting;
				Detail::Edge* head = before->followers.load(std::memory_order_acquire);
				do {
					if (head == Detail::kClosed) {
						return false;
					}
					edge.next = head;
				} while (!before->followers.compare_exchange_weak(head, &edge, std::memory_order_release, std::memory_order_acquire));
				return true;
			}

			void unblock(Node* node) {
				if (node->blockers.fetch_sub(1, std::memory_order_acq_rel) == 1) {
					submit(node);
				}
			}

			void submit(Node* node) {
				const auto p = static_cast<size_t>(node->priority);
				if (tWorkerOf == this && tWorker) {
					tWorker->deques[p].push(node);
				}
				else {
					while (!mShared[p].push(node)) {
						// Full: make room by running one of them here.
						if (Node* other = mShared[p].pop()) {
							execute(other);
						}
					}
				}
				wakeOne();
			}

			// A task put (or a Background slot let go): counted for the threads looking, and one idle worker woken. A
			// thread blocked in a wait may take only some priorities: all of those are woken, so the task finds one --
			// they sleep apart from the idle workers, which a wait's waking would otherwise wake every one of.
			void wakeOne() {
				std::atomic_thread_fence(std::memory_order_seq_cst);
				mPosted.fetch_add(1, std::memory_order_release);
				const uint32_t idle = mIdle.load(std::memory_order_relaxed);
				const uint32_t waiting = mWaiting.load(std::memory_order_relaxed);
				if (waiting > 0) {
					wakeWaiting();
				}
				if (idle > 0) {
					mWake.fetch_add(1, std::memory_order_release);
					mWake.notify_one();
				}
			}

			// The threads asleep in a wait (waitFor): a task they wait for is over, or one is put they may run.
			void wakeWaiting() {
				mWakeWaiting.fetch_add(1, std::memory_order_release);
				mWakeWaiting.notify_all();
			}

			void wakeAll() {
				mPosted.fetch_add(1, std::memory_order_release);
				wakeWaiting();
				mWake.fetch_add(1, std::memory_order_release);
				mWake.notify_all();
			}

			// A task of `lowest` priority or above, from the worker's own queue, the shared one, then the others' (taken
			// from). `capped`: a Background one only while fewer than mBackgroundMost run (`slot` then taken).
			Node* find(Worker* self, Priority lowest, bool capped, bool& slot) {
				for (size_t p = 0; p <= static_cast<size_t>(lowest); ++p) {
					const bool background = static_cast<Priority>(p) == Priority::Background;
					if (background && capped && !takeSlot()) {
						continue;
					}
					Node* node = self ? self->deques[p].take() : nullptr;
					if (!node) {
						node = mShared[p].pop();
					}
					if (!node) {
						node = steal(self, p);
					}
					if (node) {
						slot = background && capped;
						return node;
					}
					if (background && capped) {
						giveSlot();
					}
				}
				return nullptr;
			}

			Node* steal(Worker* self, size_t p) {
				if (tRandom == 0) {
					tRandom = static_cast<uint32_t>(std::hash<std::thread::id>{}(std::this_thread::get_id())) | 1u;
				}
				uint32_t seed = self ? nextRandom(self->random) : nextRandom(tRandom);
				for (int round = 0; round < 2; ++round) {
					bool lost = false;
					const uint32_t start = seed % mCount;
					for (unsigned k = 0; k < mCount; ++k) {
						Worker& victim = mWorkers[(start + k) % mCount];
						if (&victim == self) {
							continue;
						}
						if (Node* node = victim.deques[p].steal(lost)) {
							return node;
						}
					}
					if (!lost) {
						break;
					}
					++seed;
				}
				return nullptr;
			}

			bool takeSlot() {
				uint32_t running = mBackgroundRunning.load(std::memory_order_relaxed);
				do {
					if (running >= mBackgroundMost) {
						return false;
					}
				} while (!mBackgroundRunning.compare_exchange_weak(running, running + 1, std::memory_order_acq_rel, std::memory_order_relaxed));
				return true;
			}

			void giveSlot() {
				mBackgroundRunning.fetch_sub(1, std::memory_order_acq_rel);
			}

			void execute(Node* node) {
				const bool wasInTask = tInTask;
				const Priority wasPriority = tPriority;
				tInTask = true;
				tPriority = node->priority;
				{
					// Each task starts with the world open, whatever the thread running it was doing (a wait on the
					// device's thread runs others' tasks): one that may not read it says so itself (WorldGuard::Scope).
					WorldGuard::Scope world(false);
					SFE_PROFILE_ZONE(node->label);
					try {
						node->work();
					}
					catch (const std::exception& error) {
						LogsModule::Logger::LOG_ERROR("Task \"%s\" threw: %s", node->label, error.what());
					}
					catch (...) {
						LogsModule::Logger::LOG_ERROR("Task \"%s\" threw", node->label);
					}
				}
				// What it holds let go before it counts as over.
				node->work.reset();
				tInTask = wasInTask;
				tPriority = wasPriority;
				complete(node);
			}

			void complete(Node* node) {
				Detail::Edge* followers = node->followers.exchange(Detail::kClosed, std::memory_order_acq_rel);
				node->done.store(1, std::memory_order_seq_cst);
				if (node->sleepers.load(std::memory_order_seq_cst) > 0) {
					wakeWaiting();
				}
				while (followers) {
					// Read before the follower may start and be over, its edges with it.
					Detail::Edge* next = followers->next;
					Node* waiting = followers->waiting;
					followers = next;
					unblock(waiting);
				}
				const bool counted = node->counted;
				Detail::release(node);
				if (counted && mPending.fetch_sub(1, std::memory_order_acq_rel) == 1 && stopping()) {
					wakeAll();
				}
			}

			// A task a waiting thread may run inside its wait. Nested as deep as it may go, it takes up no one else's work, but
			// still what it made itself, newest first: what the task waits for is among it, and every other thread may be
			// as deep in waits of its own, none free to take it. Each one taken so is a wait nearer its end.
			Node* helpWith(Worker* self, Priority lowest) {
				if (tNested >= kMostNested) {
					if (!self) {
						return nullptr; // what it made went to the shared queues, which the workers empty
					}
					for (size_t p = 0; p <= static_cast<size_t>(lowest); ++p) {
						if (Node* node = self->deques[p].take()) {
							return node;
						}
					}
					return nullptr;
				}
				bool slot = false;
				return find(self, lowest, false, slot);
			}

			void runNested(Node* node) {
				++tNested;
				execute(node);
				--tNested;
			}

			void workerMain(Worker& self) {
				tWorker = &self;
				tWorkerOf = this;
				Debug::Profiler::nameThread("Worker", static_cast<int>(self.index) + 1);
				rankAs(Rank::Worker);
				// Out of work it looks for more a while (kSpinFor), if few others are looking (kMostLooking), then sleeps.
				bool looking = false;
				bool look = true;
				uint32_t posted = 0;
				unsigned polls = 0;
				auto since = Clock::now(), looked = since;
				const auto stopLooking = [&] {
					if (looking) {
						looking = false;
						mLooking.fetch_sub(1, std::memory_order_relaxed);
					}
				};
				for (;;) {
					if (look) {
						look = false;
						posted = mPosted.load(std::memory_order_acquire);
						bool slot = false;
						if (Node* node = find(&self, Priority::Background, true, slot)) {
							stopLooking();
							execute(node);
							if (slot) {
								giveSlot();
								// A Background task may have waited for this slot.
								wakeOne();
							}
							look = true;
							continue;
						}
						if (stopping() && idle()) {
							break;
						}
						if (!looking) {
							uint32_t now = mLooking.load(std::memory_order_relaxed);
							while (now < kMostLooking && !mLooking.compare_exchange_weak(now, now + 1, std::memory_order_relaxed)) {
							}
							looking = now < kMostLooking;
							since = looked = Clock::now();
						}
					}
					if (looking) {
						pause();
						if (const uint32_t now = mPosted.load(std::memory_order_acquire); now != posted) {
							look = true;
							continue;
						}
						if (++polls % 16 != 0) {
							continue;
						}
						const auto now = Clock::now();
						if (now - looked > kLookAgain) {
							look = true;
							looked = now;
						}
						if (now - since < kSpinFor) {
							continue;
						}
						stopLooking();
					}
					look = true;
					bool slot = false;
					const uint32_t seen = mWake.load(std::memory_order_acquire);
					mIdle.fetch_add(1, std::memory_order_seq_cst);
					std::atomic_thread_fence(std::memory_order_seq_cst);
					bool found = false;
					if (Node* node = find(&self, Priority::Background, true, slot)) {
						mIdle.fetch_sub(1, std::memory_order_relaxed);
						execute(node);
						if (slot) {
							giveSlot();
							wakeOne();
						}
						found = true;
					}
					else if (!(stopping() && idle())) {
						mWake.wait(seen, std::memory_order_acquire);
					}
					if (!found) {
						mIdle.fetch_sub(1, std::memory_order_relaxed);
					}
				}
				tWorker = nullptr;
				tWorkerOf = nullptr;
			}

			const unsigned mCount;
			unsigned mBackgroundMost = 1;
			std::unique_ptr<Worker[]> mWorkers;
			Detail::SharedQueue mShared[kPriorities];
			alignas(64) std::atomic<int64_t> mPending{ 0 };
			alignas(64) std::atomic<uint32_t> mPosted{ 0 }; // tasks put, counted for the threads looking for one
			alignas(64) std::atomic<uint32_t> mWake{ 0 };   // the idle workers sleep on it
			std::atomic<uint32_t> mIdle{ 0 };     // workers asleep with nothing to do
			std::atomic<uint32_t> mLooking{ 0 };  // idle workers looking for work before they sleep
			alignas(64) std::atomic<uint32_t> mWakeWaiting{ 0 }; // the threads asleep in a wait sleep on it
			std::atomic<uint32_t> mWaiting{ 0 };  // threads asleep in a wait
			alignas(64) std::atomic<uint32_t> mBackgroundRunning{ 0 };
			std::atomic<bool> mStopping{ false };
			bool mStopped = false;
		};

		std::mutex gLifetime;            // starting and stopping, never on a task's way
		std::atomic<Scheduler*> gScheduler{ nullptr };
		// Engine threads running their queue on the scheduler there is (pumpQueue): shutdown lets it go once none is.
		std::atomic<uint32_t> gInside{ 0 };

		// `thread`'s queue run on the workers there are now; nothing while there are none (what is in it waits for the next
		// ones). The scheduler is not let go of meanwhile: shutdown waits for the threads inside it.
		size_t pumpQueue(const Thread thread) {
			gInside.fetch_add(1, std::memory_order_seq_cst);
			size_t ran = 0;
			if (Scheduler* current = gScheduler.load(std::memory_order_seq_cst)) {
				ran = current->pump(thread);
			}
			gInside.fetch_sub(1, std::memory_order_release);
			return ran;
		}

		Scheduler* scheduler() {
			Scheduler* current = gScheduler.load(std::memory_order_acquire);
			if (current) {
				return current;
			}
			start();
			return gScheduler.load(std::memory_order_acquire);
		}

		unsigned defaultCount() {
			const unsigned cores = std::thread::hardware_concurrency();
			return cores > 2 ? cores - 1 : 2u;
		}
	}

}

namespace SFE::Tasks {
	Handle::Handle(const Handle& other) noexcept : mNode(other.mNode) {
		if (mNode) {
			Detail::retain(mNode);
		}
	}

	Handle& Handle::operator=(const Handle& other) noexcept {
		if (this != &other) {
			if (other.mNode) {
				Detail::retain(other.mNode);
			}
			reset();
			mNode = other.mNode;
		}
		return *this;
	}

	Handle& Handle::operator=(Handle&& other) noexcept {
		if (this != &other) {
			reset();
			mNode = std::exchange(other.mNode, nullptr);
		}
		return *this;
	}

	bool Handle::ready() const noexcept {
		return !mNode || mNode->done.load(std::memory_order_acquire) != 0;
	}

	void Handle::wait() const {
		if (ready()) {
			return;
		}
		// Not over: the workers that run it are there, unless it was queued for a thread that never ran its queue before
		// the workers stopped -- then it never will be.
		Scheduler* current = gScheduler.load(std::memory_order_acquire);
		if (!current) {
			LogsModule::Logger::LOG_ERROR("Tasks: waited for \"%s\", which was never run before the workers stopped", mNode->label);
			return;
		}
		current->waitFor(mNode);
	}

	void Handle::reset() noexcept {
		if (mNode) {
			Detail::release(std::exchange(mNode, nullptr));
		}
	}

	Handle run(Work work, Priority priority, const char* label) {
		return scheduler()->make(std::move(work), {}, priority, label);
	}

	Handle run(Work work, std::span<const Handle> after, Priority priority, const char* label) {
		return scheduler()->make(std::move(work), after, priority, label);
	}

	Handle runOn(Thread thread, Work work, const char* label) {
		return scheduler()->makeFor(thread, std::move(work), label);
	}

	void become(Thread thread) {
		tThread = static_cast<int>(thread);
		Detail::threadQueue(thread).owner.store(std::this_thread::get_id(), std::memory_order_release);
	}

	bool is(Thread thread) {
		return tThread == static_cast<int>(thread);
	}

	size_t pump() {
		if (tThread < 0) {
			return 0;
		}
		return pumpQueue(static_cast<Thread>(tThread));
	}

	void serve(const std::atomic<bool>& done) {
		if (tThread < 0) {
			return;
		}
		const auto thread = static_cast<Thread>(tThread);
		auto& queue = Detail::threadQueue(thread);
		// The workers there are at each turn: they may be stopped and started again while this thread serves.
		while (!done.load(std::memory_order_acquire)) {
			if (pumpQueue(thread) > 0) {
				continue;
			}
			// Asleep till a task is put: counted as asleep first, then looked for once more, so a task put in between is
			// either found or wakes it (ThreadQueue::tell).
			const uint32_t seen = queue.posted.load(std::memory_order_acquire);
			queue.asleep.store(true, std::memory_order_seq_cst);
			std::atomic_thread_fence(std::memory_order_seq_cst);
			if (pumpQueue(thread) == 0 && !done.load(std::memory_order_seq_cst)) {
				queue.posted.wait(seen, std::memory_order_acquire);
			}
			queue.asleep.store(false, std::memory_order_relaxed);
		}
		pumpQueue(thread);
	}

	void wake(Thread thread) {
		Detail::threadQueue(thread).tell();
	}

	unsigned workers() {
		return scheduler()->count();
	}

	bool onWorker() {
		return tWorker != nullptr;
	}

	void start(unsigned count) {
		std::lock_guard lock(gLifetime);
		if (gScheduler.load(std::memory_order_acquire)) {
			return;
		}
		gScheduler.store(new Scheduler(count ? count : defaultCount()), std::memory_order_release);
	}

	void waitIdle() {
		Scheduler* current = gScheduler.load(std::memory_order_acquire);
		if (!current) {
			return;
		}
		while (!current->stopping() && !current->idle()) {
			if (pump() == 0) {
				std::this_thread::yield();
			}
		}
		pump();
	}

	bool stopping() {
		Scheduler* current = gScheduler.load(std::memory_order_acquire);
		return current && current->stopping();
	}

	void shutdown() {
		std::lock_guard lock(gLifetime);
		Scheduler* current = gScheduler.load(std::memory_order_acquire);
		if (!current) {
			return;
		}
		current->stop();
		gScheduler.store(nullptr, std::memory_order_seq_cst);
		// An engine thread running its queue on it (pumpQueue) finishes first; what it waits for meanwhile that is
		// queued for the calling thread is run here.
		while (gInside.load(std::memory_order_seq_cst) > 0) {
			if (tThread < 0 || current->pump(static_cast<Thread>(tThread)) == 0) {
				std::this_thread::yield();
			}
		}
		delete current;
	}

	void parallelFor(size_t count, RangeBody body, size_t grain, const char* label) {
		if (count == 0) {
			return;
		}
		Scheduler* current = scheduler();
		const size_t helpersMost = current ? current->count() : 0;
		if (grain == 0) {
			grain = (std::max)(size_t{ 1 }, count / ((helpersMost + 1) * 4));
		}
		const size_t pieces = (count + grain - 1) / grain;
		if (pieces <= 1 || !current || current->stopping()) {
			body(0, count);
			return;
		}

		// Shared with the helpers, which may start after the caller is back: none then finds a piece left, and the
		// body (the caller's) is only called for pieces the caller waits for.
		struct Shared {
			Shared(RangeBody body, size_t count, size_t grain, size_t pieces) : body(body), count(count), grain(grain), pieces(pieces) {}

			RangeBody body;
			size_t count;
			size_t grain;
			size_t pieces;
			std::atomic<size_t> next{ 0 };
			std::atomic<size_t> finished{ 0 };
			std::atomic<bool> failed{ false };
			std::exception_ptr error;

			void work() {
				for (size_t piece = next.fetch_add(1, std::memory_order_relaxed); piece < pieces; piece = next.fetch_add(1, std::memory_order_relaxed)) {
					const size_t first = piece * grain;
					try {
						body(first, (std::min)(count, first + grain));
					}
					catch (...) {
						if (!failed.exchange(true, std::memory_order_acq_rel)) {
							error = std::current_exception();
						}
					}
					if (finished.fetch_add(1, std::memory_order_acq_rel) + 1 == pieces) {
						finished.notify_all();
					}
				}
			}
		};
		auto shared = std::make_shared<Shared>(body, count, grain, pieces);
		const Priority priority = tInTask ? tPriority : Priority::High;
		const size_t helpers = (std::min)(pieces - 1, helpersMost);
		for (size_t i = 0; i < helpers; ++i) {
			current->make([shared] { shared->work(); }, {}, priority, label);
		}
		shared->work();

		// Only the pieces others took are waited for; a thread with a queue of its own runs it meanwhile, as a piece may
		// wait for it.
		unsigned spins = 0;
		for (size_t done = shared->finished.load(std::memory_order_acquire); done < pieces; done = shared->finished.load(std::memory_order_acquire)) {
			if (tThread >= 0) {
				if (pump() == 0) {
					if (++spins < kSpins) {
						pause();
					}
					else {
						std::this_thread::yield();
					}
				}
				continue;
			}
			if (++spins < kSpins) {
				pause();
				continue;
			}
			shared->finished.wait(done, std::memory_order_acquire);
		}
		if (shared->error) {
			std::rethrow_exception(shared->error);
		}
	}
}
