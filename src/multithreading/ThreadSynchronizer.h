#pragma once

#include <functional>
#include <mutex>
#include <shared_mutex>

namespace SFE {
	// A readers-writer lock a class takes on by deriving from it; a copy or a move of that class gets a lock of its own.
	class ThreadSynchronizer {
	public:
		ThreadSynchronizer() = default;

		ThreadSynchronizer(const ThreadSynchronizer& other) {}
		ThreadSynchronizer(ThreadSynchronizer&& other) noexcept {}
		ThreadSynchronizer& operator=(const ThreadSynchronizer& other) { return *this; }
		ThreadSynchronizer& operator=(ThreadSynchronizer&& other) noexcept { return *this; }

		inline std::unique_lock<std::shared_mutex> writeLock() { return std::unique_lock(mMutex); }
		inline std::shared_lock<std::shared_mutex> readLock() { return std::shared_lock(mMutex); }

		inline void writeLock(std::function<void()> task) { if (task) { auto lock = std::unique_lock(mMutex); task(); } }
		inline void readLock(std::function<void()> task) { if (task) { auto lock = std::shared_lock(mMutex); task(); } }
	private:
		std::shared_mutex mMutex{};
	};
}
