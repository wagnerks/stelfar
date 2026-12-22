#include <string>
#include <vector>

#include "EngineTestFixture.h"
#include "core/Clocks.h"
#include "core/WorldStop.h"
#include "systemsModule/SystemManager.h"

namespace {
	struct Counted : ecss::System {
		void update(float) override { ++runs; }
		int runs = 0;
	};
	struct Kept : Counted {};
	struct Stopped : Counted {};
	struct Ticking : Counted {};
}

namespace SFE::EngineTests {
	// Stopped, the simulation's clock and the animation clock stand where they are; let go, they go on from there, the
	// time it stood not counted and nothing caught up.
	TEST(WorldStop, TheClocksStandAndGoOnFromThere) {
		const Finally done([] { WorldStop::ask(false); step(); });
		step();
		WorldStop::ask(true);
		EXPECT_FALSE(WorldStop::stopped()) << "not till the next frame begins";
		step();
		EXPECT_TRUE(WorldStop::stopped());
		const double stood = Clocks::simulation();
		const double animation = Engine::instance()->animationClock();
		step(30);
		EXPECT_DOUBLE_EQ(Clocks::simulation(), stood) << "the simulation's clock went on";
		EXPECT_DOUBLE_EQ(Engine::instance()->animationClock(), animation) << "the animation clock went on";
		EXPECT_EQ(Clocks::step(), 0.f);
		EXPECT_FALSE(Clocks::stillPicture()) << "a stop is no still picture: the panels and the rest of the frame go on";
		EXPECT_FALSE(Clocks::restarting()) << "nor do the pictures made over frames start again";

		WorldStop::ask(false);
		step(10);
		EXPECT_FALSE(WorldStop::stopped());
		EXPECT_NEAR(Clocks::simulation() - stood, 9.0 * kFrameTime, 1e-5) << "the time it stood counted, or it did not go on";
		EXPECT_FLOAT_EQ(Clocks::step(), kFrameTime);
	}

	// While it stands, only those that keep running run; the tick systems are not stepped, and none of what they did not
	// tick is caught up after.
	TEST(WorldStop, OnlyWhatKeepsRunningRuns) {
		const Finally done([] { WorldStop::ask(false); step(); });
		step();
		ecss::SystemManager systems;
		systems.createSystem<Kept>();
		systems.createSystem<Stopped>();
		systems.createSystem<Ticking>();
		systems.addRootSystems<Kept, Stopped>();
		systems.addTickSystems<Ticking>(60);
		systems.setStepTickSystems(true);
		WorldStop::keepRunning(systems.getSystem<Kept>());
		const auto* kept = systems.getSystem<Kept>();
		const auto* stopped = systems.getSystem<Stopped>();
		const auto* ticking = systems.getSystem<Ticking>();

		systems.update(kFrameTime);
		EXPECT_EQ(kept->runs, 1);
		EXPECT_EQ(stopped->runs, 1);
		EXPECT_EQ(ticking->runs, 1);

		WorldStop::ask(true);
		step();
		for (int frame = 0; frame < 5; ++frame) {
			systems.update(kFrameTime);
		}
		EXPECT_EQ(kept->runs, 6) << "it keeps running";
		EXPECT_EQ(stopped->runs, 1) << "it ran with the world stopped";
		EXPECT_EQ(ticking->runs, 1) << "ticked with the world stopped";

		WorldStop::ask(false);
		step();
		systems.update(kFrameTime);
		EXPECT_EQ(stopped->runs, 2);
		EXPECT_EQ(ticking->runs, 2) << "what it did not tick was caught up";
	}
}
