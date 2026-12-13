#include <atomic>
#include <chrono>
#include <sstream>
#include <string>
#include <thread>
#include <utility>

#include <json/reader.h>
#include <json/value.h>

#include "EngineTestFixture.h"
#include "core/Pending.h"
#include "runtimeBridge/RuntimeBridge.h"

// What is left to load or make for the picture (SFE::Pending): each part's count asked every frame, those of one name
// summed, the frames in a row with none left counted, a part gone no longer asked; the frame each count takes in, and a
// change loaded once every count takes it in and none has any left; and the bridge's `pending` saying it.
namespace SFE::EngineTests {
	namespace {
		size_t leftOf(const Pending::State& state, const std::string& name) {
			for (const auto& part : state.parts) {
				if (part.name == name) {
					return part.left;
				}
			}
			return 0;
		}
		bool told(const Pending::State& state, const std::string& name) {
			for (const auto& part : state.parts) {
				if (part.name == name) {
					return true;
				}
			}
			return false;
		}
		uint64_t takesInOf(const Pending::State& state, const std::string& name) {
			for (const auto& part : state.parts) {
				if (part.name == name) {
					return part.takesIn;
				}
			}
			return 0;
		}
		// Whether a part other than `name` has some left: the engine's own may, and then the quiet is not this test's.
		bool othersLeft(const Pending::State& state, const std::string& name) {
			for (const auto& part : state.parts) {
				if (part.name != name && part.left > 0) {
					return true;
				}
			}
			return false;
		}
		// Whether a part other than `name` has some left or does not take in `frame` yet: then whether all is there is not
		// this test's to say.
		bool othersHold(const Pending::State& state, const std::string& name, const uint64_t frame) {
			for (const auto& part : state.parts) {
				if (part.name != name && (part.left > 0 || part.takesIn <= frame)) {
					return true;
				}
			}
			return false;
		}
	}

	// A frame asks every part, and a part's count is what it says then.
	TEST(Pending, EachFrameAsksEveryPart) {
		std::atomic<size_t> left{ 3 };
		const Pending::Source source("test: a part", [&] { return left.load(); });
		step();
		EXPECT_EQ(leftOf(Pending::state(), "test: a part"), 3u);
		left = 1;
		step();
		EXPECT_EQ(leftOf(Pending::state(), "test: a part"), 1u);
	}

	// Two of a name are one part, their counts summed.
	TEST(Pending, OneNameIsOnePartSummed) {
		const Pending::Source a("test: twice", [] { return size_t{ 2 }; });
		const Pending::Source b("test: twice", [] { return size_t{ 5 }; });
		step();
		const auto state = Pending::state();
		EXPECT_EQ(leftOf(state, "test: twice"), 7u);
		size_t named = 0;
		for (const auto& part : state.parts) {
			named += part.name == "test: twice" ? 1 : 0;
		}
		EXPECT_EQ(named, 1u);
	}

	// While a part has some left there is no quiet; once none has, each frame adds one to it.
	TEST(Pending, QuietCountsTheFramesInARowWithNoneLeft) {
		std::atomic<size_t> left{ 1 };
		const Pending::Source source("test: quiet", [&] { return left.load(); });
		step(3);
		EXPECT_EQ(Pending::state().quiet, 0u);
		left = 0;
		step();
		auto state = Pending::state();
		if (othersLeft(state, "test: quiet")) {
			GTEST_SKIP() << "the engine's own parts are not done: " << Pending::json();
		}
		const uint64_t first = state.quiet;
		EXPECT_GE(first, 1u);
		step(4);
		state = Pending::state();
		EXPECT_EQ(state.quiet, first + 4);
		left = 2;
		step();
		EXPECT_EQ(Pending::state().quiet, 0u);
	}

	// A count takes in the frame before the one asking, or the older one its part says; never one not drawn yet. Two of a
	// name take in the older of theirs, and the state the oldest of all.
	TEST(Pending, ACountTakesInTheFrameBeforeOrTheOlderItSays) {
		std::atomic<uint64_t> learnt{ 0 };
		const Pending::Source plain("test: as it goes", [] { return size_t{ 0 }; });
		const Pending::Source later("test: later", [] { return size_t{ 0 }; }, [&] { return learnt.load(); });
		step();
		auto state = Pending::state();
		EXPECT_EQ(takesInOf(state, "test: as it goes"), state.frame - 1);
		EXPECT_EQ(takesInOf(state, "test: later"), 0u);
		EXPECT_EQ(state.takesIn, 0u);
		learnt = state.frame - 1;
		step(3);
		state = Pending::state();
		EXPECT_EQ(takesInOf(state, "test: later"), state.frame - 4);
		learnt = Pending::kCurrent;
		step();
		state = Pending::state();
		EXPECT_EQ(takesInOf(state, "test: later"), state.frame - 1);
		learnt = state.frame + 100;
		step();
		state = Pending::state();
		EXPECT_EQ(takesInOf(state, "test: later"), state.frame - 1);
		{
			const Pending::Source behind("test: later", [] { return size_t{ 0 }; }, [] { return uint64_t{ 2 }; });
			step();
			EXPECT_EQ(takesInOf(Pending::state(), "test: later"), 2u);
		}
	}

	// All a change asks for is there once every count takes in the frame it was made on and none has any left: not while a
	// part learns only of the frames before, nor while one has some left.
	TEST(Pending, AChangeIsLoadedOnceEveryCountTakesItInAndNoneIsLeft) {
		std::atomic<uint64_t> learnt{ 0 };
		std::atomic<size_t> left{ 0 };
		const Pending::Source part("test: a change", [&] { return left.load(); }, [&] { return learnt.load(); });
		step();
		const uint64_t changed = Pending::now();
		learnt = changed - 1;
		step(3);
		EXPECT_FALSE(Pending::loadedSince(changed));
		learnt = changed;
		step();
		EXPECT_FALSE(Pending::loadedSince(changed));
		learnt = changed + 1;
		left = 2;
		step();
		EXPECT_FALSE(Pending::loadedSince(changed));
		left = 0;
		// The engine's own parts take the frame in as they learn of it: the textures' by a plan every so many seconds.
		const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		step();
		while (othersHold(Pending::state(), "test: a change", changed) && std::chrono::steady_clock::now() < until) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
			step();
		}
		if (othersHold(Pending::state(), "test: a change", changed)) {
			GTEST_SKIP() << "the engine's own parts are not done: " << Pending::json();
		}
		EXPECT_TRUE(Pending::loadedSince(changed));
	}

	// A part the device's thread looks at in every frame it records takes in the frame it last looked on, or, not looking
	// on the last one recorded (not drawn), is current; one that never looked is current too.
	TEST(Pending, APartOnTheDeviceTakesInTheFrameItLookedOnWhileItLooks) {
		EXPECT_EQ(Pending::onDevice(0, 0), Pending::kCurrent);
		EXPECT_EQ(Pending::onDevice(0, 40), Pending::kCurrent);
		EXPECT_EQ(Pending::onDevice(40, 40), 40u);
		EXPECT_EQ(Pending::onDevice(41, 40), 41u);
		EXPECT_EQ(Pending::onDevice(39, 40), Pending::kCurrent);
	}

	// A part gone is no longer asked; one moved is asked once, under the one it moved to.
	TEST(Pending, APartGoneIsNoLongerAskedAndOneMovedOnce) {
		{
			const Pending::Source source("test: gone", [] { return size_t{ 4 }; });
			step();
			EXPECT_TRUE(told(Pending::state(), "test: gone"));
		}
		step();
		EXPECT_FALSE(told(Pending::state(), "test: gone"));

		Pending::Source first("test: moved", [] { return size_t{ 1 }; });
		Pending::Source second(std::move(first));
		step();
		EXPECT_EQ(leftOf(Pending::state(), "test: moved"), 1u);
		Pending::Source third("test: replaced", [] { return size_t{ 6 }; });
		third = std::move(second);
		step();
		EXPECT_EQ(leftOf(Pending::state(), "test: moved"), 1u);
		EXPECT_FALSE(told(Pending::state(), "test: replaced"));
	}

	// A part made and gone on another thread while the frames ask.
	TEST(Pending, PartsComeAndGoOnAnyThread) {
		std::atomic<bool> stop{ false };
		std::thread other([&] {
			while (!stop) {
				const Pending::Source source("test: a worker's", [] { return size_t{ 1 }; });
			}
		});
		step(20);
		stop = true;
		other.join();
		step();
		EXPECT_FALSE(told(Pending::state(), "test: a worker's"));
	}

	// The bridge's `pending` says the frame, the quiet, the frame all counts take in, each part's count, and how far behind
	// the frame before each part is that is, as JSON.
	TEST(Pending, TheBridgeSaysItAsJson) {
		const Pending::Source source("test: the bridge's", [] { return size_t{ 9 }; }, [] { return uint64_t{ 1 }; });
		step(2);
		const std::string said = RuntimeBridge::RuntimeBridge::instance()->runCommand("pending");
		const auto from = said.find('{');
		ASSERT_NE(from, std::string::npos) << said;
		Json::Value value;
		Json::CharReaderBuilder reader;
		std::string errors;
		std::istringstream in(said.substr(from));
		ASSERT_TRUE(Json::parseFromStream(reader, in, &value, &errors)) << errors;
		EXPECT_EQ(value["left"]["test: the bridge's"].asUInt64(), 9u);
		EXPECT_EQ(value["quiet"].asUInt64(), 0u);
		const auto state = Pending::state();
		EXPECT_EQ(value["frame"].asUInt64(), state.frame);
		EXPECT_EQ(value["takesIn"].asUInt64(), state.takesIn);
		EXPECT_LE(value["takesIn"].asUInt64(), 1u);
		EXPECT_EQ(value["behind"]["test: the bridge's"].asUInt64(), state.frame - 2);
	}
}
