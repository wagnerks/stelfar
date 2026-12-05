#include "renderModule/DeviceThread.h"

#include <atomic>
#include <thread>

#include "core/Engine.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"

namespace SFE::Render::DeviceThread {
	namespace {
		std::thread gThread;
		std::atomic<bool> gRunning{ false };
		std::atomic<bool> gDone{ false };
	}

	void start(Tasks::Work bind) {
		if (gRunning.load(std::memory_order_acquire)) {
			return;
		}
		gDone.store(false, std::memory_order_release);
		std::atomic<bool> begun{ false };
		gThread = std::thread([&begun, bind = std::move(bind)]() mutable {
			Debug::Profiler::nameThread("Render");
			Tasks::become(Tasks::Thread::Render);
			if (bind) {
				bind();
			}
			if (auto* rhi = Engine::instance()->rhi()) {
				rhi->bindDeviceThread();
			}
			gRunning.store(true, std::memory_order_release);
			begun.store(true, std::memory_order_release);
			begun.notify_one();
			Tasks::serve(gDone);
		});
		begun.wait(false, std::memory_order_acquire);
		LogsModule::Logger::LOG_INFO("render thread started: the device is used from it");
	}

	void stop(Tasks::Work unbind) {
		if (!gRunning.load(std::memory_order_acquire)) {
			return;
		}
		// After whatever was queued before it, on the thread: the device let go of there, and the thread told to end.
		const auto last = Tasks::runOn(Tasks::Thread::Render, [unbind = std::move(unbind)]() mutable {
			if (unbind) {
				unbind();
			}
			gRunning.store(false, std::memory_order_release);
			gDone.store(true, std::memory_order_release);
		}, "Render thread's end");
		if (!last.valid()) {
			// The workers stopped first: the thread is told to end and drains its queue on its way out.
			gDone.store(true, std::memory_order_release);
			Tasks::wake(Tasks::Thread::Render);
		}
		gThread.join();
		gRunning.store(false, std::memory_order_release);
		// The device's thread is this one again, as in the load.
		if (auto* rhi = Engine::instance()->rhi()) {
			rhi->bindDeviceThread();
		}
	}

	bool running() {
		return gRunning.load(std::memory_order_acquire);
	}

	bool here() {
		return running() ? Tasks::is(Tasks::Thread::Render) : Engine::isMainThread();
	}

	void run(Tasks::Work work, const char* label) {
		if (here()) {
			work();
			return;
		}
		if (!running()) {
			// Not the main thread, and no render thread: the main thread is the device's, as in the load. Its queue
			// takes it, run where it pumps (between frames, and in its waits).
			const auto queued = Tasks::runOn(Tasks::Thread::Main, std::move(work), label);
			queued.wait();
			return;
		}
		const auto queued = Tasks::runOn(Tasks::Thread::Render, std::move(work), label);
		if (!queued.valid()) {
			LogsModule::Logger::LOG_ERROR("DeviceThread: \"%s\" asked for while the workers stop: not run", label);
			return;
		}
		queued.wait();
	}

	void make(Tasks::Work work, const char* label) {
		const auto* rhi = Engine::instance()->rhi();
		if (rhi && rhi->anyThread()) {
			work();
			return;
		}
		run(std::move(work), label);
	}

	Tasks::Handle post(Tasks::Work work, const char* label) {
		if (here()) {
			work();
			return {};
		}
		return Tasks::runOn(running() ? Tasks::Thread::Render : Tasks::Thread::Main, std::move(work), label);
	}
}
