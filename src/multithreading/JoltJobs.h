#pragma once

#include <atomic>

#include <Jolt/Jolt.h>
#include <Jolt/Core/FixedSizeFreeList.h>
#include <Jolt/Core/JobSystemWithBarrier.h>

#include "multithreading/Tasks.h"

namespace SFE::Tasks {
	// Jolt's jobs on the engine's workers (Tasks), in place of a pool of Jolt's own threads beside them. A barrier's waiter
	// runs its jobs too (JobSystemWithBarrier), so a step goes on where no worker is free.
	class JoltJobs final : public JPH::JobSystemWithBarrier {
	public:
		// `concurrency`: how many threads a step is spread over, the waiting one among them (Jolt cuts its work into
		// that many jobs); 0: every worker and the waiting thread. `priority`: its jobs' among the other tasks.
		JoltJobs(JPH::uint maxJobs, JPH::uint maxBarriers, int concurrency = 0, Priority priority = Priority::High);
		// Waits for its jobs still queued: each holds a job of this list.
		~JoltJobs() override;

		int GetMaxConcurrency() const override { return mConcurrency; }
		JobHandle CreateJob(const char* name, JPH::ColorArg color, const JobFunction& function, JPH::uint32 dependencies = 0) override;

	protected:
		void QueueJob(Job* job) override;
		void QueueJobs(Job** jobs, JPH::uint count) override;
		void FreeJob(Job* job) override;

	private:
		using Jobs = JPH::FixedSizeFreeList<Job>;
		Jobs mJobs;
		int mConcurrency;
		Priority mPriority;
		std::atomic<int> mQueued{ 0 }; // tasks made and not over
	};
}
