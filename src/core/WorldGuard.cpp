#include "core/WorldGuard.h"

#include <cstdint>
#include <mutex>
#include <stacktrace>
#include <string>
#include <string_view>
#include <unordered_set>

#include "logsModule/logger.h"

namespace SFE::WorldGuard {
	thread_local bool tClosed = false;

	void reached(const char* what) {
		// The place it was read from, by the two calls above this one (the accessor's and its caller's, or the caller's
		// and its own where the accessor was inlined): each said once.
		size_t key = std::hash<std::string_view>{}(what);
		for (const auto& frame : std::stacktrace::current(1, 2)) {
			key = (key ^ reinterpret_cast<uintptr_t>(frame.native_handle())) * 1099511628211ull;
		}
		static std::mutex mutex;
		static std::unordered_set<size_t> said;
		{
			std::lock_guard lock(mutex);
			if (!said.insert(key).second) {
				return;
			}
		}
		const auto trace = std::to_string(std::stacktrace::current(1, 6));
		LogsModule::Logger::LOG_ERROR("%s while the world is closed to this thread (WorldGuard: the device's thread "
			"recording a frame), from:\n%s", what, trace.c_str());
	}
}
