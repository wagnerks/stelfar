#include <vector>

#include <gtest/gtest.h>

#include "core/LoadProgress.h"

// How far a load has got (SFE::LoadProgress::shareOf), told by the last load of its name: a stage ended in both stands at
// the share it ended at then; from the last one ended the time goes on towards the next one's share and stops there; a
// load of a name never timed has none; and none goes past kMost before it ends.
namespace SFE::EngineTests {
	namespace {
		using LoadProgress::Mark;
		using LoadProgress::shareOf;

		// The last load: 10 s, its stages ended at 2 s, 6 s and 9 s.
		const std::vector<Mark> kBefore{ { "device#0", 2.0 }, { "systems#0", 6.0 }, { "scene#0", 9.0 } };
		constexpr double kTotal = 10.0;
	}

	TEST(LoadProgress, NoneBeforeNoShare) {
		EXPECT_LT(shareOf({}, 0.0, {}, 3.0), 0.0);
		EXPECT_LT(shareOf(kBefore, 0.0, {}, 3.0), 0.0);
	}

	TEST(LoadProgress, GoesWithTheTimeAsTheLastLoadDid) {
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, {}, 0.0), 0.0);
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, {}, 1.0), 0.1);
	}

	TEST(LoadProgress, StopsAtTheNextStageItHasNotEnded) {
		// Slower than the last: 5 s in and the device not made yet -- where the last had it made at 2 s, no further.
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, {}, 5.0), 0.2);
	}

	TEST(LoadProgress, AStageEndedStandsWhereItEndedThen) {
		// Faster: the device made at 1 s stands at 2 s of the last, and goes on from there.
		const std::vector<Mark> ended{ { "device#0", 1.0 } };
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, ended, 1.0), 0.2);
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, ended, 3.0), 0.4);
		// And stops at the systems' end however long they take.
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, ended, 30.0), 0.6);
	}

	TEST(LoadProgress, AStageTheLastHadNotIsPassedOver) {
		const std::vector<Mark> ended{ { "device#0", 2.0 }, { "new#0", 3.0 } };
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, ended, 3.0), 0.3);
	}

	TEST(LoadProgress, NeverPastTheMostBeforeItEnds) {
		const std::vector<Mark> ended{ { "device#0", 2.0 }, { "systems#0", 6.0 }, { "scene#0", 9.0 } };
		EXPECT_DOUBLE_EQ(shareOf(kBefore, kTotal, ended, 20.0), LoadProgress::kMost);
	}
}
