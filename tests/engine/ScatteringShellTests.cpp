#include <gtest/gtest.h>
#include "renderModule/ScatteringShell.h"

namespace SFE::EngineTests {
	namespace {
		constexpr Render::ScatteringShell shell{ 10., 12., { 0.1, 0.2, 0.3 }, 0.01, 2., 1., 0.5 };
	}

	TEST(ScatteringShell, AViewFromOutsideStopsAtTheOpaqueCore) {
		const auto ray = shell.segment({ 0, 20, 0 }, { 0, -1, 0 });
		EXPECT_DOUBLE_EQ(ray.start, 8.);
		EXPECT_DOUBLE_EQ(ray.end, 10.);
		EXPECT_TRUE(ray.hitsCore);
		const auto limb = shell.segment({ 11, 20, 0 }, { 0, -1, 0 });
		EXPECT_FALSE(limb.hitsCore);
		EXPECT_NEAR(limb.end - limb.start, 2. * std::sqrt(23.), 1.e-10);
		EXPECT_GT(shell.radiance({ 0, 20, 0 }, { 0, -1, 0 }, { 0, 1, 0 }).x, 0.f);
	}

	TEST(ScatteringShell, LightIsAttenuatedOnlyInsideTheShell) {
		const auto t = shell.transmission({ 0, 10, 0 }, { 0, 1, 0 });
		EXPECT_GT(t.x, t.y);
		EXPECT_GT(t.y, t.z);
		EXPECT_NEAR(t.x, std::exp(-0.2 * (1 - std::exp(-1.)) - 0.01 * (1 - std::exp(-2.))), 1.e-5);
		EXPECT_FLOAT_EQ(shell.transmission({ 0, 11, 0 }, { 0, -1, 0 }).x, 0.f);
		EXPECT_FLOAT_EQ(shell.transmission({ 0, 20, 0 }, { 0, 1, 0 }).x, 1.f);
		EXPECT_FLOAT_EQ(shell.radiance({ 0, 20, 0 }, { 0, 1, 0 }, { 0, 1, 0 }).x, 0.f);
	}
}
