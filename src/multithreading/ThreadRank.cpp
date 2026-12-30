#include "ThreadRank.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <algorithm>

#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace SFE::Tasks {
#ifdef _WIN32
	void rankAs(const Rank rank) {
		SetThreadPriority(GetCurrentThread(), rank == Rank::Frame ? THREAD_PRIORITY_ABOVE_NORMAL : THREAD_PRIORITY_NORMAL);
	}

	bool beforeWorkers() { return GetThreadPriority(GetCurrentThread()) > THREAD_PRIORITY_NORMAL; }
#elif defined(__linux__)
	namespace {
		// A worker's niceness over the frame's: a third of the time a thread of the frame gets where the two are on one core.
		constexpr int kAfter = 5;
		constexpr int kLast = 19; // the system has no rank after it

		// A worker's niceness: over the program's own, the main thread's, as it was started.
		int workers() { return (std::min)(getpriority(PRIO_PROCESS, static_cast<id_t>(getpid())) + kAfter, kLast); }
	}

	void rankAs(const Rank rank) {
		if (rank == Rank::Worker) {
			setpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid)), workers());
		}
	}

	bool beforeWorkers() {
		return getpriority(PRIO_PROCESS, static_cast<id_t>(syscall(SYS_gettid))) < workers();
	}
#else
	void rankAs(Rank) {}
	bool beforeWorkers() { return false; }
#endif
}
