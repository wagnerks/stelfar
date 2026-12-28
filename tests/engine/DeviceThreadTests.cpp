#include <atomic>
#include <chrono>
#include <thread>
#include <vector>

#include "EngineTestFixture.h"
#include "multithreading/Tasks.h"
#include "renderModule/DeviceThread.h"

// The device's thread (Render::DeviceThread), as the engine the tests share runs it since its start: what is asked of it
// runs there, in the order asked, whether it was asleep or not; a wait on it from the main thread or a worker is no
// deadlock when the work waited for asks the other in turn; and stopped, it runs what was queued before it lets go.
namespace SFE::EngineTests {
	// Asked of it between Engine::init and Engine::initThread (EngineTestMain.cpp), as a window's display put on it before the
	// start asks: done right there, on the main thread.
	bool gRanBeforeTheStart = false;
	TEST(DeviceThread, BeforeTheStartItIsTheMainThread) {
		EXPECT_TRUE(gRanBeforeTheStart);
	}

	// Work posted, then waited for: each on the device's thread, not the caller's, in the order given.
	TEST(DeviceThread, RunsWhatItIsAskedOnItsOwnThreadInOrder) {
		ASSERT_TRUE(Render::DeviceThread::running());
		EXPECT_FALSE(Render::DeviceThread::here());

		std::vector<int> order;
		std::vector<std::thread::id> threads;
		for (int i = 0; i < 100; ++i) {
			Render::DeviceThread::post([&order, &threads, i] {
				order.push_back(i);
				threads.push_back(std::this_thread::get_id());
			});
		}
		bool here = false;
		std::thread::id ranOn;
		Render::DeviceThread::run([&] {
			here = Render::DeviceThread::here();
			ranOn = std::this_thread::get_id();
		});
		EXPECT_TRUE(here);
		EXPECT_NE(ranOn, std::this_thread::get_id());
		ASSERT_EQ(order.size(), 100u);
		for (int i = 0; i < 100; ++i) {
			EXPECT_EQ(order[i], i);
			EXPECT_EQ(threads[i], ranOn);
		}
	}

	// Asked after it has had nothing to do for a while (asleep in Tasks::serve), it wakes for it.
	TEST(DeviceThread, WakesFromSleepForWorkAsked) {
		for (int round = 0; round < 20; ++round) {
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
			std::atomic<int> ran{ 0 };
			Render::DeviceThread::run([&] { ran.fetch_add(1); });
			ASSERT_EQ(ran.load(), 1) << "round " << round;
		}
	}

	// Work on the device's thread run right there when it asks the device itself; a worker it waits for that asks the
	// device meanwhile is run by the device's wait; and the main thread's waiting on the device runs what the device asks
	// of the main thread.
	TEST(DeviceThread, WaitsThatAskEachOtherDoNotDeadlock) {
		const auto main = std::this_thread::get_id();
		std::atomic<int> nested{ 0 };
		std::atomic<int> fromWorker{ 0 };
		std::thread::id mainRanOn;
		Render::DeviceThread::run([&] {
			Render::DeviceThread::run([&] { nested.fetch_add(1); });
			const auto worker = Tasks::run([&] {
				Render::DeviceThread::run([&] { fromWorker.fetch_add(1); });
			}, Tasks::Priority::High);
			worker.wait();
			Tasks::runOn(Tasks::Thread::Main, [&] { mainRanOn = std::this_thread::get_id(); }).wait();
		});
		EXPECT_EQ(nested.load(), 1);
		EXPECT_EQ(fromWorker.load(), 1);
		EXPECT_EQ(mainRanOn, main);
	}

	// Work the main thread posts while the device's thread is in other work (a frame, waiting for its parts recorded on the
	// workers) runs after that work, not inside its wait: the main thread's "begin the next frame", run inside the frame
	// being recorded, began the GPU's frame slot again halfway through its commands.
	TEST(DeviceThread, WorkPostedMeanwhileRunsAfterTheWorkItIsIn) {
		std::atomic<bool> started{ false };
		std::atomic<bool> posted{ false };
		std::atomic<int> next{ 0 };
		int nextInside = -1;
		const auto frame = Render::DeviceThread::post([&] {
			started.store(true);
			Tasks::run([&] {
				while (!posted.load()) {
					std::this_thread::yield();
				}
				// Long enough for the device's wait to have taken the posted work up, had it run it there.
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
			}, Tasks::Priority::High).wait();
			nextInside = next.load();
		}, "Frame");
		while (!started.load()) {
			std::this_thread::yield();
		}
		Render::DeviceThread::post([&] { next.fetch_add(1); }, "Next frame's begin");
		posted.store(true);
		frame.wait();
		Render::DeviceThread::run([] {});
		EXPECT_EQ(nextInside, 0);
		EXPECT_EQ(next.load(), 1);
	}

	// From many workers at once: each piece of work run once, on the device's thread.
	TEST(DeviceThread, ManyAskingAtOnceEachRunOnce) {
		std::atomic<int> ran{ 0 };
		std::atomic<int> elsewhere{ 0 };
		Tasks::forEach(size_t{ 400 }, [&](size_t) {
			Render::DeviceThread::run([&] {
				ran.fetch_add(1);
				if (!Render::DeviceThread::here()) {
					elsewhere.fetch_add(1);
				}
			});
		}, 1);
		EXPECT_EQ(ran.load(), 400);
		EXPECT_EQ(elsewhere.load(), 0);
	}

	// The workers stopped and started again while it serves (a test's, an engine's after another): what is asked of it
	// after runs, on the workers there are then.
	TEST(DeviceThread, ServesOnAcrossTheWorkersStoppedAndStartedAgain) {
		std::thread::id before;
		Render::DeviceThread::run([&] { before = std::this_thread::get_id(); });
		for (int round = 0; round < 3; ++round) {
			Tasks::shutdown();
			Tasks::start(round == 1 ? 2u : 0u);
			std::thread::id ranOn;
			std::atomic<int> fromWorker{ 0 };
			Render::DeviceThread::run([&] {
				ranOn = std::this_thread::get_id();
				Tasks::run([&] { fromWorker.fetch_add(1); }, Tasks::Priority::High).wait();
			});
			EXPECT_EQ(ranOn, before) << "round " << round;
			EXPECT_EQ(fromWorker.load(), 1) << "round " << round;
		}
	}

	// Stopped, it runs what was queued first, then the work it lets go with, on itself; the main thread is the device's
	// after. Started again, the device is on its thread again.
	TEST(DeviceThread, StopsAfterWhatWasQueuedAndStartsAgain) {
		std::atomic<int> queued{ 0 };
		for (int i = 0; i < 10; ++i) {
			Render::DeviceThread::post([&] { queued.fetch_add(1); });
		}
		std::thread::id unboundOn;
		int queuedAtUnbind = -1;
		Render::DeviceThread::stop([&] {
			unboundOn = std::this_thread::get_id();
			queuedAtUnbind = queued.load();
		});
		EXPECT_FALSE(Render::DeviceThread::running());
		EXPECT_EQ(queuedAtUnbind, 10);
		EXPECT_NE(unboundOn, std::this_thread::get_id());
		EXPECT_TRUE(Render::DeviceThread::here()); // the main thread's again

		std::thread::id boundOn;
		Render::DeviceThread::start([&] { boundOn = std::this_thread::get_id(); });
		EXPECT_TRUE(Render::DeviceThread::running());
		EXPECT_FALSE(Render::DeviceThread::here());
		std::thread::id ranOn;
		Render::DeviceThread::run([&] { ranOn = std::this_thread::get_id(); });
		EXPECT_EQ(ranOn, boundOn);
	}
}
