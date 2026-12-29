#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <vector>

#include <Jolt/Jolt.h>

#include "EngineTestFixture.h"
#include "multithreading/JoltJobs.h"
#include "multithreading/Tasks.h"
#include "multithreading/ThreadRank.h"

// The engine's workers (Tasks): every task run once whoever makes it, a task after the ones it waits for, a wait inside a
// task that never runs out of workers, Background work that never takes them all, a loop spread over them, what is
// queued for the main thread run only there, and Jolt's jobs on them. On the one set of workers the whole run shares.
namespace SFE::EngineTests {
	namespace {
		using Clock = std::chrono::steady_clock;

		// Spins till `flag` is set or `seconds` pass; whether it was set.
		bool waitFor(const std::atomic<bool>& flag, double seconds = 10.0) {
			const auto until = Clock::now() + std::chrono::duration_cast<Clock::duration>(std::chrono::duration<double>(seconds));
			while (!flag.load()) {
				if (Clock::now() > until) {
					return false;
				}
				std::this_thread::yield();
			}
			return true;
		}
	}

	// Where there is more work than cores, a frame's thread is given one before the workers, by the system's own rank of them.
	TEST(Tasks, TheFramesThreadsGoBeforeTheWorkers) {
		bool frame = false, worker = true;
		std::thread([&] {
			Tasks::rankAs(Tasks::Rank::Frame);
			frame = Tasks::beforeWorkers();
		}).join();
		// On a worker itself, never on this thread as it waits.
		std::atomic<bool> done{ false };
		const auto asked = Tasks::run([&] {
			worker = Tasks::beforeWorkers();
			done = true;
		});
		ASSERT_TRUE(waitFor(done));
		EXPECT_TRUE(frame) << "or the tests were started at the last rank there is";
		EXPECT_FALSE(worker);
	}

	// Made from many threads at once, from the workers' own tasks too (their own queues, taken from by the others): each
	// task runs once, none is lost.
	TEST(Tasks, EveryTaskRunsOnceWhoeverMakesIt) {
		constexpr int kMakers = 8;
		constexpr int kEach = 4000;
		std::vector<std::atomic<int>> ran(kMakers * kEach * 2);
		std::vector<std::thread> makers;
		std::vector<std::vector<Tasks::Handle>> handles(kMakers);
		for (int m = 0; m < kMakers; ++m) {
			makers.emplace_back([&, m] {
				for (int i = 0; i < kEach; ++i) {
					const int index = (m * kEach + i) * 2;
					// Each task makes one more from inside, on the worker that runs it.
					handles[m].push_back(Tasks::run([&ran, index] {
						ran[index].fetch_add(1);
						Tasks::run([&ran, index] { ran[index + 1].fetch_add(1); }, Tasks::Priority::Normal).wait();
					}, static_cast<Tasks::Priority>(i % 3)));
				}
			});
		}
		for (auto& maker : makers) {
			maker.join();
		}
		for (auto& list : handles) {
			for (auto& handle : list) {
				ASSERT_TRUE(handle.valid());
				handle.wait();
				EXPECT_TRUE(handle.ready());
			}
		}
		for (size_t i = 0; i < ran.size(); ++i) {
			ASSERT_EQ(ran[i].load(), 1) << "task " << i;
		}
	}

	// A task made after others starts once every one of them is over -- those over already and those never made
	// counting as over -- and not before.
	TEST(Tasks, TaskAfterOthersStartsOnceTheyAreOver) {
		std::atomic<bool> release{ false };
		std::atomic<int> before{ 0 };
		std::vector<Tasks::Handle> first;
		for (int i = 0; i < 6; ++i) { // past the four edges a task keeps in itself
			first.push_back(Tasks::run([&] {
				waitFor(release);
				before.fetch_add(1);
			}, Tasks::Priority::Normal));
		}
		const auto over = Tasks::run([] {}, Tasks::Priority::High);
		over.wait();
		first.push_back(over);
		first.push_back(Tasks::Handle{});
		std::atomic<int> seen{ -1 };
		const auto after = Tasks::run([&] { seen.store(before.load()); }, std::span<const Tasks::Handle>(first), Tasks::Priority::High);
		std::this_thread::sleep_for(std::chrono::milliseconds(20));
		EXPECT_FALSE(after.ready()) << "started while the ones it waits for run";
		release.store(true);
		after.wait();
		EXPECT_EQ(seen.load(), 6) << "started before all were over";

		// A diamond: two after one, one after both.
		std::vector<int> order;
		std::mutex orderLock;
		const auto note = [&](int step) {
			std::lock_guard lock(orderLock);
			order.push_back(step);
		};
		const auto top = Tasks::run([&] { note(0); });
		const auto left = Tasks::run([&] { note(1); }, { top });
		const auto right = Tasks::run([&] { note(1); }, { top });
		Tasks::run([&] { note(2); }, { left, right }).wait();
		EXPECT_EQ(order, (std::vector<int>{ 0, 1, 1, 2 }));
	}

	// Tasks that each wait for one they make, many more of them than there are workers, and a tree of waits as deep as
	// a recursion: a waiting worker runs the others meanwhile, so the workers never all sit waiting.
	TEST(Tasks, WaitingInsideTasksNeverRunsOutOfWorkers) {
		const unsigned count = Tasks::workers() * 8;
		std::atomic<unsigned> children{ 0 };
		std::vector<Tasks::Handle> parents;
		for (unsigned i = 0; i < count; ++i) {
			parents.push_back(Tasks::run([&children] {
				Tasks::run([&children] {
					std::this_thread::sleep_for(std::chrono::microseconds(200));
					children.fetch_add(1);
				}, Tasks::Priority::Normal).wait();
			}, Tasks::Priority::Normal));
		}
		for (const auto& parent : parents) {
			parent.wait();
		}
		EXPECT_EQ(children.load(), count);

		struct Tree {
			static int sum(int depth) {
				if (depth == 0) {
					return 1;
				}
				int left = 0;
				const auto task = Tasks::run([&left, depth] { left = sum(depth - 1); }, Tasks::Priority::High);
				const int right = sum(depth - 1);
				task.wait();
				return left + right;
			}
		};
		int total = 0;
		Tasks::run([&total] { total = Tree::sum(14); }, Tasks::Priority::High).wait();
		EXPECT_EQ(total, 1 << 14);
	}

	// A wait taken up with other tasks as deep as a thread may go still runs the task it waits for, which is in its own
	// queue where no one else may be free to take it. Two workers and far more waiting tasks than they nest: each worker,
	// and the thread making them, goes in as deep as it may, and every one of them must still come out. Stopped after a
	// while rather than left hanging, which is how it went when the deepest wait took nothing at all.
	TEST(Tasks, AWaitAsDeepAsItGoesStillRunsWhatItWaitsFor) {
		Tasks::shutdown();
		Tasks::start(2);
		std::atomic<bool> over{ false };
		std::thread watchdog([&over] {
			if (!waitFor(over, 30.0)) {
				std::fprintf(stderr, "Tasks.AWaitAsDeepAsItGoesStillRunsWhatItWaitsFor: deadlocked\n");
				std::fflush(stderr);
				std::_Exit(1);
			}
		});
		constexpr int kParents = 2000;
		std::atomic<int> children{ 0 };
		std::vector<Tasks::Handle> parents;
		parents.reserve(kParents);
		for (int i = 0; i < kParents; ++i) {
			parents.push_back(Tasks::run([&children] {
				Tasks::run([&children] { children.fetch_add(1); }, Tasks::Priority::Normal).wait();
			}, Tasks::Priority::High));
		}
		for (const auto& parent : parents) {
			parent.wait();
		}
		over = true;
		watchdog.join();
		EXPECT_EQ(children.load(), kParents);
		// The rest of the run on the default workers again.
		Tasks::shutdown();
	}

	// Background work as long as it likes never takes every worker: High work made while it runs is done at once, and
	// never more Background tasks run together than there are workers less the ones kept for the rest.
	TEST(Tasks, BackgroundNeverTakesEveryWorker) {
		const unsigned workers = Tasks::workers();
		if (workers < 2) {
			GTEST_SKIP() << "one worker: Background may take it";
		}
		std::atomic<bool> release{ false };
		std::atomic<unsigned> running{ 0 };
		std::atomic<unsigned> most{ 0 };
		std::vector<Tasks::Handle> slow;
		for (unsigned i = 0; i < workers * 2; ++i) {
			slow.push_back(Tasks::run([&] {
				const unsigned now = running.fetch_add(1) + 1;
				unsigned seen = most.load();
				while (now > seen && !most.compare_exchange_weak(seen, now)) {
				}
				waitFor(release);
				running.fetch_sub(1);
			}, Tasks::Priority::Background));
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
		std::atomic<bool> highRan{ false };
		Tasks::run([&] { highRan.store(true); }, Tasks::Priority::High);
		EXPECT_TRUE(waitFor(highRan, 2.0)) << "High work waited behind Background work";
		std::atomic<bool> normalRan{ false };
		Tasks::run([&] { normalRan.store(true); }, Tasks::Priority::Normal);
		EXPECT_TRUE(waitFor(normalRan, 2.0)) << "Normal work waited behind Background work";
		EXPECT_LT(most.load(), workers) << "Background work took every worker";
		EXPECT_GE(most.load(), 1u);
		release.store(true);
		for (const auto& task : slow) {
			task.wait();
		}
	}

	// Workers asleep after a quiet stretch wake for a task made on a thread that is none of theirs.
	TEST(Tasks, SleepingWorkersWakeForATask) {
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		std::atomic<bool> ran{ false };
		std::thread outside([&] { Tasks::run([&] { ran.store(true); }, Tasks::Priority::Normal); });
		outside.join();
		EXPECT_TRUE(waitFor(ran, 2.0));
	}

	// A loop over a range: each index once, whatever the grain, from outside a task and inside one (nested in another
	// loop), and what a piece throws thrown to the caller.
	TEST(Tasks, ParallelForCoversEachIndexOnce) {
		for (const size_t grain : { size_t{ 0 }, size_t{ 1 }, size_t{ 7 }, size_t{ 100000 } }) {
			std::vector<std::atomic<int>> hit(10007);
			Tasks::forEach(hit.size(), [&](size_t i) { hit[i].fetch_add(1); }, grain);
			for (size_t i = 0; i < hit.size(); ++i) {
				ASSERT_EQ(hit[i].load(), 1) << "index " << i << ", grain " << grain;
			}
		}

		std::vector<std::atomic<int>> nested(64 * 64);
		Tasks::run([&] {
			Tasks::forEach(size_t{ 64 }, [&](size_t row) {
				Tasks::forEach(size_t{ 64 }, [&](size_t column) { nested[row * 64 + column].fetch_add(1); });
			});
		}, Tasks::Priority::Normal).wait();
		for (size_t i = 0; i < nested.size(); ++i) {
			ASSERT_EQ(nested[i].load(), 1) << "nested index " << i;
		}

		std::vector<int> values(1000);
		std::iota(values.begin(), values.end(), 0);
		std::atomic<long long> sum{ 0 };
		Tasks::forEach(values.begin(), values.end(), [&](int value) { sum.fetch_add(value); });
		EXPECT_EQ(sum.load(), 999LL * 1000 / 2);

		EXPECT_THROW(Tasks::forEach(size_t{ 1000 }, [](size_t i) {
			if (i == 500) {
				throw std::runtime_error("piece");
			}
		}, 10), std::runtime_error);
	}

	// What is queued for the main thread runs there, where it pumps or waits: a worker waiting for it while the main
	// thread waits for the worker is no deadlock.
	TEST(Tasks, MainThreadTasksRunOnTheMainThread) {
		ASSERT_TRUE(Tasks::is(Tasks::Thread::Main));
		const auto main = std::this_thread::get_id();
		std::thread::id ranOn;
		const auto worker = Tasks::run([&] {
			Tasks::runOn(Tasks::Thread::Main, [&] { ranOn = std::this_thread::get_id(); }, "Main thread test").wait();
		}, Tasks::Priority::Normal);
		worker.wait();
		EXPECT_EQ(ranOn, main);

		std::atomic<int> pumped{ 0 };
		Tasks::runOn(Tasks::Thread::Main, [&] { pumped.fetch_add(1); });
		Tasks::runOn(Tasks::Thread::Main, [&] { pumped.fetch_add(1); });
		EXPECT_EQ(Tasks::pump(), 2u);
		EXPECT_EQ(pumped.load(), 2);
		EXPECT_EQ(Tasks::pump(), 0u);
	}

	// A future gives back what its task returned, or throws what it threw; one that goes waits for its task first.
	TEST(Tasks, FutureGivesBackTheResultOrTheError) {
		auto answer = Tasks::async([] { return 42; });
		EXPECT_EQ(answer.get(), 42);
		EXPECT_FALSE(answer.valid());

		auto failing = Tasks::async([]() -> int { throw std::runtime_error("no"); });
		EXPECT_THROW(failing.get(), std::runtime_error);

		auto flag = std::make_shared<std::atomic<bool>>(false);
		{
			auto slow = Tasks::async([flag] {
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				flag->store(true);
			}, Tasks::Priority::Background);
		}
		EXPECT_TRUE(flag->load()) << "a future that went did not wait for its task";

		// A task that throws is over all the same, and its handle says so.
		const auto thrown = Tasks::run([] { throw std::runtime_error("logged"); });
		thrown.wait();
		EXPECT_TRUE(thrown.ready());
	}

	// Jolt's jobs on the workers: a barrier waits for jobs, each run once, a job made with a dependency run once it is
	// let go, the barrier's own thread running them too.
	TEST(Tasks, JoltJobsRunOnTheWorkers) {
		Tasks::JoltJobs jobs(1024, 8, 0, Tasks::Priority::High);
		EXPECT_EQ(jobs.GetMaxConcurrency(), static_cast<int>(Tasks::workers()) + 1);
		std::vector<std::atomic<int>> ran(200);
		auto* barrier = jobs.CreateBarrier();
		std::atomic<int> afterRan{ 0 };
		auto after = jobs.CreateJob("after", JPH::Color::sRed, [&] { afterRan.fetch_add(1); }, 1);
		barrier->AddJob(after);
		for (size_t i = 0; i < ran.size(); ++i) {
			auto job = jobs.CreateJob("job", JPH::Color::sGreen, [&ran, i] { ran[i].fetch_add(1); });
			barrier->AddJob(job);
		}
		after.RemoveDependency();
		jobs.WaitForJobs(barrier);
		jobs.DestroyBarrier(barrier);
		for (size_t i = 0; i < ran.size(); ++i) {
			ASSERT_EQ(ran[i].load(), 1) << "job " << i;
		}
		EXPECT_EQ(afterRan.load(), 1);
	}
}
