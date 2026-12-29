#include <algorithm>
#include <chrono>
#include <cmath>
#include <atomic>
#include <thread>
#include <vector>

#include "EngineTestFixture.h"
#include "core/Clocks.h"

namespace SFE::Clocks {
	double drawnNext(double was, double at, double advance); // Clocks.cpp
}

namespace SFE::EngineTests {
	// Under a fixed step the simulation's clock is the sum of the frames' steps, not the wall clock.
	TEST(Clocks, SimulationGoesByTheFrameSteps) {
		step();
		const double before = Clocks::simulation();
		step(30);
		EXPECT_NEAR(Clocks::simulation() - before, 30.0 * kFrameTime, 1e-6);
	}

	// Held, the animation clock stands at the time asked for, whatever the frames do; released, it goes on from where it
	// would have been, as if it had run all along.
	TEST(Clocks, HeldAnimationClockStandsStillThenGoesOn) {
		step();
		const double before = Engine::instance()->animationClock();
		Clocks::hold(40.0);
		step();
		EXPECT_DOUBLE_EQ(Engine::instance()->animationClock(), 40.0);
		EXPECT_TRUE(Clocks::held());
		EXPECT_TRUE(Clocks::stillPicture()) << "a held frame is a still picture";
		step(9);
		EXPECT_DOUBLE_EQ(Engine::instance()->animationClock(), 40.0) << "the held clock moved";
		Clocks::release();
		step();
		EXPECT_FALSE(Clocks::held());
		EXPECT_NEAR(Engine::instance()->animationClock() - before, 11.0 * kFrameTime, 1e-5) << "it did not go on underneath";
	}

	// What moves by the animation clock's steps stands still while it is held, the jumps onto the hold and off it not
	// counted as time gone by.
	TEST(Clocks, StepIsNothingWhileHeld) {
		step();
		EXPECT_FLOAT_EQ(Clocks::step(), kFrameTime);
		Clocks::hold(1e6);
		step();
		EXPECT_EQ(Clocks::step(), 0.f) << "the jump onto the hold counted";
		step();
		EXPECT_EQ(Clocks::step(), 0.f);
		Clocks::release();
		step();
		EXPECT_FLOAT_EQ(Clocks::step(), kFrameTime) << "the jump off the hold counted";
	}

	// The pictures made over frames start again on the first frame of a hold, and only on it.
	TEST(Clocks, PicturesStartAgainOnTheFirstHeldFrame) {
		step();
		EXPECT_FALSE(Clocks::restarting());
		Clocks::hold(40.0);
		step();
		EXPECT_TRUE(Clocks::restarting()) << "not on the first held frame";
		step();
		EXPECT_FALSE(Clocks::restarting()) << "again on the next";
		Clocks::release();
		step();
		EXPECT_FALSE(Clocks::restarting()) << "on a release";
	}

	// Frames stepping the world, a budget of work never runs out: what a frame does is what is due, however long it takes.
	TEST(Clocks, BudgetNeverRunsOutWhenFramesStep) {
		step();
		ASSERT_TRUE(Clocks::stepped());
		const Clocks::Budget budget(0.0);
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		EXPECT_TRUE(budget.left()) << "a stepped frame's budget ran out on the wall clock";
		EXPECT_EQ(budget.until(), std::chrono::steady_clock::time_point::max());
	}

	// A frame begun as one of a world running in real time (not run: that would move the frames' clock on by the wall's
	// for the tests after), taken back on every way out of the test by frames stepping it again.
	namespace {
		void beginRealTimeFrame() {
			Clocks::beginFrame(-1.0, 0.0);
		}
	}

	// In real time the moment a frame shows goes on by the frames' even steps, however unevenly the frames come on the
	// wall clock, and stays within a few milliseconds of the simulation's clock: read off that clock as each frame came,
	// what is drawn between physics' steps was drawn early or late by the frames' bursts, and juddered. On frames given,
	// not slept for: a busy machine's sleeps are as uneven as it is busy.
	TEST(Clocks, DrawnGoesByTheFramesEvenSteps) {
		std::vector<double> gaps;
		std::vector<double> drawnSteps;
		std::vector<double> wallSteps;
		double at = 100.0;
		double was = Clocks::drawnNext(-1.0, at, 0.0);
		EXPECT_DOUBLE_EQ(was, at) << "the first frame shows the clock itself";
		for (int i = 0; i < 240; ++i) {
			gaps.push_back(i % 2 ? 0.026 : 0.004);
			at += gaps.back();
			// The engine's step: the mean of the last eight.
			double advance = 0.0;
			const size_t from = gaps.size() > 8 ? gaps.size() - 8 : 0;
			for (size_t k = from; k < gaps.size(); ++k) {
				advance += gaps[k];
			}
			advance /= static_cast<double>(gaps.size() - from);
			const double drawn = Clocks::drawnNext(was, at, advance);
			EXPECT_GE(drawn, was) << "it went back";
			EXPECT_LE(std::abs(drawn - at), 0.012 + 1e-9) << "frame " << i << " strayed from the simulation's clock";
			if (i >= 8) {
				drawnSteps.push_back(drawn - was);
				wallSteps.push_back(gaps.back());
			}
			was = drawn;
		}
		const auto spread = [](const std::vector<double>& v) {
			double mean = 0.0;
			for (const double x : v) {
				mean += x;
			}
			mean /= static_cast<double>(v.size());
			double sum = 0.0;
			for (const double x : v) {
				sum += (x - mean) * (x - mean);
			}
			return std::sqrt(sum / static_cast<double>(v.size()));
		};
		EXPECT_LT(spread(drawnSteps), 0.4 * spread(wallSteps)) << "the moments drawn went as unevenly as the frames came";
	}

	// A frame of a quarter of a second: the moment shown is by the clock again at once, and on the next, short, not back.
	TEST(Clocks, DrawnComesUpAfterALongFrame) {
		const double after = Clocks::drawnNext(100.0, 100.25, 0.016);
		EXPECT_NEAR(after, 100.25, 0.012 + 1e-9);
		EXPECT_GE(Clocks::drawnNext(after, 100.254, 0.05), after);
	}

	// What frames begun in real time show is by the simulation's clock, which runs on by itself: the frame read it between
	// the two readings here.
	TEST(Clocks, DrawnKeepsByTheClockInRealTime) {
		const Finally stepAgain([] { step(); });
		beginRealTimeFrame();
		ASSERT_FALSE(Clocks::stepped());
		double was = Clocks::drawn();
		for (int i = 0; i < 8; ++i) {
			std::this_thread::sleep_for(std::chrono::milliseconds(i % 2 ? 26 : 4));
			const double before = Clocks::simulation();
			Clocks::beginFrame(-1.0, 0.015);
			const double after = Clocks::simulation();
			const double at = Clocks::drawn();
			EXPECT_GE(at, was) << "it went back";
			EXPECT_GE(at, before - 0.012 - 1e-6) << "frame " << i << " fell behind the simulation's clock";
			EXPECT_LE(at, (std::max)(was, after + 0.012 + 1e-6)) << "frame " << i << " ran ahead of the simulation's clock";
			was = at;
		}
	}

	// Frames stepping the world, the moment shown is the simulation's clock itself.
	TEST(Clocks, DrawnIsTheSimulationsClockWhenFramesStep) {
		step(3);
		EXPECT_DOUBLE_EQ(Clocks::drawn(), Clocks::simulation());
	}

	// In real time it is the wall clock's milliseconds, as before.
	TEST(Clocks, BudgetIsMillisecondsInRealTime) {
		const Finally stepAgain([] { step(); });
		beginRealTimeFrame();
		ASSERT_FALSE(Clocks::stepped());
		EXPECT_FALSE(Clocks::Budget(0.0).left()) << "no time is time left";
		const Clocks::Budget budget(5.0);
		EXPECT_TRUE(Clocks::Budget(60000.0).left());
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
		EXPECT_FALSE(budget.left()) << "5 ms lasted 10";
	}

	// Frames stepping the world, work in flight is waited for where it is looked for, so its result lands on that frame
	// however long it takes; in real time it is taken only once it is done.
	TEST(Clocks, WorkInFlightIsWaitedForWhenFramesStep) {
		step();
		ASSERT_TRUE(Clocks::stepped());
		auto slow = Tasks::async([] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); return 7; }, Tasks::Priority::Background);
		EXPECT_TRUE(Clocks::ready(slow)) << "not waited for";
		EXPECT_EQ(slow.get(), 7);

		const Finally stepAgain([] { step(); });
		beginRealTimeFrame();
		std::atomic<bool> done{ false };
		const auto job = Tasks::run([&done] {
			while (!done.load()) {
				std::this_thread::yield();
			}
		}, Tasks::Priority::Background);
		EXPECT_FALSE(Clocks::ready(job)) << "in real time, taken before it was done";
		done.store(true);
		job.wait();
		EXPECT_TRUE(Clocks::ready(job));
	}

	// Work that waits on the main thread for something (what goes to the device, as a model's load does) is not waited
	// for in a deadlock: the main thread does that meanwhile.
	TEST(Clocks, WaitingForWorkServesTheMainThread) {
		step();
		ASSERT_TRUE(Clocks::stepped());
		ASSERT_TRUE(Engine::isMainThread());
		bool served = false;
		const auto load = Tasks::run([&served] {
			Tasks::runOn(Tasks::Thread::Main, [&served] { served = true; }).wait();
		}, Tasks::Priority::Background);
		EXPECT_TRUE(Clocks::ready(load));
		EXPECT_TRUE(served);
	}
}
