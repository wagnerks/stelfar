#pragma once

#include <atomic>
#include <functional>
#include <mutex>
#include <vector>

namespace SFE::Render {
	// What other threads ask of the device's thread that only it may do -- a write through its context or its open list,
	// a release of what its lists may still name -- kept in the order asked and done by it when it next looks (drain):
	// before each list it begins and each submit, and before a write or a release of its own, so what was asked first is
	// done first whoever asked. Looking when nothing was asked is one load.
	class DeviceMailbox {
	public:
		void post(std::function<void()> call) {
			std::lock_guard lock(mMutex);
			mCalls.push_back(std::move(call));
			mAny.store(true, std::memory_order_release);
		}

		// The device's thread: every call posted so far, in order. A call that posts again is done by the next drain, or
		// by one it makes itself.
		void drain() {
			if (!mAny.load(std::memory_order_acquire)) {
				return;
			}
			std::vector<std::function<void()>> calls;
			{
				std::lock_guard lock(mMutex);
				calls.swap(mCalls);
				mAny.store(false, std::memory_order_relaxed);
			}
			for (auto& call : calls) {
				call();
			}
		}

		// Everything asked dropped undone (the device let go of).
		void clear() {
			std::lock_guard lock(mMutex);
			mCalls.clear();
			mAny.store(false, std::memory_order_relaxed);
		}

	private:
		std::mutex mMutex;
		std::vector<std::function<void()>> mCalls;
		std::atomic<bool> mAny{ false };
	};
}
