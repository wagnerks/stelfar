#include <string>
#include <vector>

#include "EngineTestFixture.h"
#include "core/Clocks.h"
#include "core/InputFocus.h"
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

	using SFE::CoreModule::InputEventType;
	using SFE::CoreModule::InputKey;

	// Says what keys it heard.
	struct Listener : SFE::CoreModule::InputObserver {
		Listener() {
			onKeyEvent = [this](InputKey key, InputEventType type) {
				heard.push_back(std::to_string(static_cast<int>(key)) + (type == InputEventType::PRESS ? " down" : type == InputEventType::RELEASE ? " up" : " held"));
			};
		}
		std::vector<std::string> heard;
	};

	void key(const InputKey which, const bool down) {
		SFE::CoreModule::InputHandler::injectKey(static_cast<int>(which), static_cast<int>(down ? InputEventType::PRESS : InputEventType::RELEASE));
	}

	const std::string kA = std::to_string(static_cast<int>(InputKey::KEY_A));
	const std::string kB = std::to_string(static_cast<int>(InputKey::KEY_B));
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

	// Taken, the input goes to the one alone; what the others held down they are told let go of then, so nothing goes on
	// walking, and held on past the letting go it is not told pressed again.
	TEST(InputFocus, TakenItGoesToTheOneAlone) {
		Listener world;
		Listener menu;
		key(InputKey::KEY_A, true);
		EXPECT_EQ(world.heard, std::vector<std::string>{ kA + " down" });
		EXPECT_EQ(menu.heard, std::vector<std::string>{ kA + " down" });
		world.heard.clear();
		menu.heard.clear();

		CoreModule::InputFocus::take(&menu);
		const Finally done([&] { CoreModule::InputFocus::letGo(&menu); });
		EXPECT_EQ(world.heard, std::vector<std::string>{ kA + " up" }) << "not told it was let go";
		EXPECT_TRUE(menu.heard.empty()) << "the one taking it heard the others told";
		world.heard.clear();

		key(InputKey::KEY_B, true);
		key(InputKey::KEY_B, false);
		EXPECT_TRUE(world.heard.empty()) << "the rest heard a key while it was taken";
		EXPECT_EQ(menu.heard, (std::vector<std::string>{ kB + " down", kB + " up" }));

		CoreModule::InputFocus::letGo(&menu);
		menu.heard.clear();
		key(InputKey::KEY_B, true);
		key(InputKey::KEY_B, false);
		key(InputKey::KEY_A, false);
		EXPECT_EQ(world.heard, (std::vector<std::string>{ kB + " down", kB + " up", kA + " up" }));
		EXPECT_EQ(menu.heard, (std::vector<std::string>{ kB + " down", kB + " up", kA + " up" }));
	}

	// A claimed key goes to the one who claimed it, the rest to everyone as ever.
	TEST(InputFocus, AClaimedKeyGoesToWhoClaimedIt) {
		Listener first;
		Listener second;
		CoreModule::InputFocus::claim(&first, InputKey::KEY_A);
		CoreModule::InputFocus::claim(&second, InputKey::KEY_A);
		const Finally done([&] { CoreModule::InputFocus::unclaim(&first, InputKey::KEY_A); });
		key(InputKey::KEY_A, true);
		key(InputKey::KEY_A, false);
		key(InputKey::KEY_B, true);
		key(InputKey::KEY_B, false);
		EXPECT_EQ(first.heard, (std::vector<std::string>{ kA + " down", kA + " up", kB + " down", kB + " up" }));
		EXPECT_EQ(second.heard, (std::vector<std::string>{ kB + " down", kB + " up" })) << "the second claim took it";
	}
}
