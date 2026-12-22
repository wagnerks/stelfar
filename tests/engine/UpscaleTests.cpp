#include <gtest/gtest.h>

#include "rhi/Upscale.h"

// Which way of the device's upscaler draws a render up (rhi/Upscale.h, upscaleModeFor): the one that takes the render's
// size and is made for the width nearest it.
namespace {
	using SFE::Render::UpscaleMode;
	using SFE::Render::upscaleModeFor;

	// For a 3840 x 2160 output: performance made for half and taking a third to two thirds, quality made for two thirds and
	// taking half to the whole, and one the device does not have.
	const UpscaleMode kModes[] = {
		{ 1920, 1080, 1280, 720, 2560, 1440 },
		{ 2560, 1440, 1920, 1080, 3840, 2160 },
		{},
	};
}

TEST(Upscale, TheModeMadeForTheNearestWidth) {
	EXPECT_EQ(upscaleModeFor(kModes, 3, 1920, 1080), 0);
	EXPECT_EQ(upscaleModeFor(kModes, 3, 2573, 1447), 1);
	// Both take it: the nearer one made for it.
	EXPECT_EQ(upscaleModeFor(kModes, 3, 2200, 1237), 0);
	EXPECT_EQ(upscaleModeFor(kModes, 3, 2300, 1294), 1);
}

TEST(Upscale, OnlyAModeThatTakesTheSize) {
	// Past every mode's least, or its height out of range: none.
	EXPECT_EQ(upscaleModeFor(kModes, 3, 1000, 562), -1);
	EXPECT_EQ(upscaleModeFor(kModes, 3, 1920, 700), -1);
	// Only quality takes the whole.
	EXPECT_EQ(upscaleModeFor(kModes, 3, 3840, 2160), 1);
}

TEST(Upscale, AModeTheDeviceHasNotIsNeverPicked) {
	const UpscaleMode none[] = { {}, {} };
	EXPECT_EQ(upscaleModeFor(none, 2, 0, 0), -1);
	EXPECT_EQ(upscaleModeFor(none, 2, 1920, 1080), -1);
}
