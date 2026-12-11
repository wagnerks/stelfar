#include <gtest/gtest.h>

#include <cmath>
#include <deque>
#include <functional>

#include "renderModule/GeometryBudget.h"

using SFE::Render::GeometryBudget;
using SFE::Render::GeometryBudgetSettings;

namespace {
	constexpr float kFrame = 1.f / 60.f;

	// A GPU whose time over the passes is `cost` of the scale the frames it measures were drawn with: those three frames
	// back, as a device's timestamps come.
	struct Frames {
		GeometryBudget budget;
		GeometryBudgetSettings settings;
		std::function<float(float)> cost;
		std::deque<float> drawnWith{ 1.f, 1.f, 1.f };
		float mostSeen = 1.f;
		float fastestOctavesASecond = 0.f;

		void run(const float seconds) {
			for (int i = 0; i < static_cast<int>(seconds / kFrame); ++i) {
				const float before = budget.scale();
				budget.step(cost(drawnWith.front()), kFrame, settings);
				drawnWith.pop_front();
				drawnWith.push_back(budget.scale());
				mostSeen = (std::max)(mostSeen, budget.scale());
				fastestOctavesASecond = (std::max)(fastestOctavesASecond, std::abs(std::log2(budget.scale() / before)) / kFrame);
			}
		}
	};
}

TEST(GeometryBudget, OffItHoldsTheErrorsAsSet) {
	Frames f;
	f.settings.budgetMs = 0.f;
	f.cost = [](float) { return 40.f; };
	f.run(5.f);
	EXPECT_EQ(f.budget.scale(), 1.f);
	EXPECT_FALSE(f.budget.held());
}

TEST(GeometryBudget, OverTheBudgetTheErrorGrowsTillTheTimeIsWithinIt) {
	Frames f;
	f.settings = { .budgetMs = 6.f, .most = 8.f, .deadZone = 0.1f, .rate = 1.f };
	// Half the time is what the error moves: twice the error, that half a quarter.
	f.cost = [](float scale) { return 4.f + 8.f / (scale * scale); };
	f.run(10.f);
	EXPECT_LE(f.budget.smoothed(), 6.f * 1.1f);
	EXPECT_GE(f.budget.smoothed(), 6.f * 0.9f);
	EXPECT_GT(f.budget.scale(), 1.f);
	EXPECT_LE(f.budget.scale(), 8.f);
	EXPECT_FALSE(f.budget.held());
	EXPECT_LE(f.fastestOctavesASecond, 1.f + 1e-3f);

	// It holds there: within the dead zone nothing moves.
	const float settled = f.budget.scale();
	f.run(5.f);
	EXPECT_NEAR(f.budget.scale(), settled, 1e-4f);

	// The scene lighter: back to the errors as set, and no further.
	f.cost = [](float scale) { return 1.f + 2.f / scale; };
	f.run(10.f);
	EXPECT_EQ(f.budget.scale(), 1.f);
}

TEST(GeometryBudget, ItNeverGrowsTheErrorPastItsMost) {
	Frames f;
	f.settings = { .budgetMs = 6.f, .most = 2.f, .deadZone = 0.1f, .rate = 2.f };
	f.cost = [](float scale) { return 10.f + 8.f / scale; };
	f.run(10.f);
	EXPECT_LE(f.mostSeen, 2.f + 1e-4f);
	EXPECT_NEAR(f.budget.scale(), 2.f, 1e-4f);
}

TEST(GeometryBudget, GrowthThatBuysNothingIsGivenBackAndHeld) {
	Frames f;
	f.settings = { .budgetMs = 6.f, .most = 8.f, .deadZone = 0.1f, .rate = 1.f };
	// Held back by what no error moves.
	f.cost = [](float) { return 9.f; };
	f.run(10.f);
	EXPECT_TRUE(f.budget.held());
	EXPECT_EQ(f.budget.scale(), 1.f);
	// It tried no more than an octave and a smoothing's worth on the way.
	EXPECT_LE(f.mostSeen, std::exp2(1.f + GeometryBudget::kSmoothing));

	// The time rising past where it gave up is a new scene: it grows again, and gives back again for nothing.
	f.cost = [](float scale) { return 9.f * 1.5f + 6.f / scale; };
	f.run(1.f);
	EXPECT_FALSE(f.budget.held());
	EXPECT_GT(f.budget.scale(), 1.f);
}

TEST(GeometryBudget, AnOctaveThatPaysIsKeptAndTheNextJudgedAgain) {
	Frames f;
	f.settings = { .budgetMs = 6.f, .most = 16.f, .deadZone = 0.05f, .rate = 1.f };
	// The first octave takes much off, the rest nothing: it keeps the first and gives the second back.
	f.cost = [](float scale) { return scale < 2.f ? 12.f - 4.f * (scale - 1.f) : 8.f; };
	f.run(20.f);
	EXPECT_TRUE(f.budget.held());
	EXPECT_NEAR(f.budget.scale(), 2.f, 0.25f);
}

TEST(GeometryBudget, FramesWithNoTimeMoveNothing) {
	GeometryBudget budget;
	const GeometryBudgetSettings settings{ .budgetMs = 6.f, .most = 8.f, .deadZone = 0.1f, .rate = 1.f };
	for (int i = 0; i < 600; ++i) {
		budget.step(-1.f, kFrame, settings);
	}
	EXPECT_EQ(budget.scale(), 1.f);
	EXPECT_LT(budget.smoothed(), 0.f);
	// And a hitch's long frame moves it no more than a quarter of a second does.
	budget.step(20.f, 0.f, settings);
	budget.step(20.f, 30.f, settings);
	EXPECT_LE(budget.scale(), std::exp2(0.25f) + 1e-4f);
}
