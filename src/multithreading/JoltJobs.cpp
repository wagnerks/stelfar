#include "JoltJobs.h"

#include <thread>

#if defined(__SANITIZE_THREAD__)
// What the thread checker is not to tell of Jolt, which is so by its making (every program with its physics in it asks this):
// - its tree of the bodies' boxes is walked by queries while a step widens the boxes and puts bodies in, each number an atomic
//   written alone; a query reads four of them at once, plain, and an old one of them is a box as it was (QuadTree.h);
// - a body is looked up by its number while another is put in after it: the list of them never moves, room made for all of
//   them at the start, and how many there are is read plain, as it was or one more (BodyManager::AddBody);
// - a query holds the tree and then a body, a step holds the bodies and asks the tree: both hold the tree shared, and the one
//   that takes it whole takes it with nothing else in hand (BroadPhaseQuadTree::FrameSync).
// Asked as the checker starts, before it can watch anything: not watched itself.
extern "C" __attribute__((used, visibility("default"), no_sanitize("thread"))) const char* __tsan_default_suppressions() {
	return "race:JPH::QuadTree::Node::EncapsulateChildBounds\n"
		"race:JPH::QuadTree::AtomicNodeID::CompareExchange\n"
		"race:JPH::BodyManager::AddBody\n"
		"deadlock:JPH::BroadPhaseQuadTree::\n";
}
#endif

namespace SFE::Tasks {
	JoltJobs::JoltJobs(const JPH::uint maxJobs, const JPH::uint maxBarriers, const int concurrency, const Priority priority)
		: JobSystemWithBarrier(maxBarriers)
		, mConcurrency(concurrency > 0 ? concurrency : static_cast<int>(workers()) + 1)
		, mPriority(priority) {
		mJobs.Init(maxJobs, maxJobs);
	}

	JoltJobs::~JoltJobs() {
		while (mQueued.load(std::memory_order_acquire) > 0) {
			std::this_thread::yield();
		}
	}

	JPH::JobHandle JoltJobs::CreateJob(const char* name, const JPH::ColorArg color, const JobFunction& function, const JPH::uint32 dependencies) {
		JPH::uint32 index;
		for (;;) {
			index = mJobs.ConstructObject(name, color, this, function, dependencies);
			if (index != Jobs::cInvalidObjectIndex) {
				break;
			}
			JPH_ASSERT(false, "No jobs available!");
			std::this_thread::yield();
		}
		Job* job = &mJobs.Get(index);
		// Held by the handle: the job may be over and freed as soon as it is queued.
		JobHandle handle(job);
		if (dependencies == 0) {
			QueueJob(job);
		}
		return handle;
	}

	void JoltJobs::QueueJob(Job* job) {
		job->AddRef();
		mQueued.fetch_add(1, std::memory_order_relaxed);
		// A job a barrier's waiter ran already is not run again (Job::Execute).
		const Handle made = run([this, job] {
			job->Execute();
			job->Release();
			mQueued.fetch_sub(1, std::memory_order_release);
		}, mPriority, "Physics job");
		if (!made.valid()) {
			// The workers are stopping: the barrier's waiter runs it.
			job->Release();
			mQueued.fetch_sub(1, std::memory_order_release);
		}
	}

	void JoltJobs::QueueJobs(Job** jobs, const JPH::uint count) {
		for (JPH::uint i = 0; i < count; ++i) {
			QueueJob(jobs[i]);
		}
	}

	void JoltJobs::FreeJob(Job* job) {
		mJobs.DestructObject(job);
	}
}
