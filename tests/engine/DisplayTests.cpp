#include <optional>

#include <gtest/gtest.h>

#include "windowsModule/Window.h"

// What Alt+Enter turns the player's display into (Render::displayToggled): the whole screen from a window and a window
// from the whole screen, each as last set, borderless or a window of the same size the first time; the share of it
// drawn and the frame's timings never turned with it.
namespace SFE::EngineTests {
	namespace {
		using Render::DisplayMode;
		using Render::DisplaySettings;

		DisplaySettings shown(DisplayMode mode, int width, int height, float scale = 1.f, bool frameInfo = true) {
			return { .mode = mode, .width = width, .height = height, .scale = scale, .frameInfo = frameInfo };
		}
	}

	TEST(Display, AWindowGoesBorderlessTheFirstTime) {
		const auto next = Render::displayToggled(shown(DisplayMode::Windowed, 1920, 1080), std::nullopt, std::nullopt);
		EXPECT_EQ(next.mode, DisplayMode::Borderless);
		EXPECT_EQ(next.width, 1920);   // setDisplay fits it to the monitor
		EXPECT_EQ(next.height, 1080);
	}

	TEST(Display, TheWholeScreenGoesToAWindowOfItsSizeTheFirstTime) {
		for (const auto mode : { DisplayMode::Borderless, DisplayMode::Fullscreen }) {
			const auto next = Render::displayToggled(shown(mode, 2560, 1440), std::nullopt, std::nullopt);
			EXPECT_EQ(next.mode, DisplayMode::Windowed);
			EXPECT_EQ(next.width, 2560);   // setDisplay makes it the largest window that fits
			EXPECT_EQ(next.height, 1440);
		}
	}

	TEST(Display, EachGoesBackToTheOtherAsItWasLastSet) {
		const auto window = shown(DisplayMode::Windowed, 1600, 900);
		const auto full = shown(DisplayMode::Fullscreen, 1920, 1080);
		const auto toFull = Render::displayToggled(window, window, full);
		EXPECT_EQ(toFull.mode, DisplayMode::Fullscreen);
		EXPECT_EQ(toFull.width, 1920);
		EXPECT_EQ(toFull.height, 1080);
		const auto back = Render::displayToggled(toFull, window, full);
		EXPECT_EQ(back.mode, DisplayMode::Windowed);
		EXPECT_EQ(back.width, 1600);
		EXPECT_EQ(back.height, 900);
	}

	TEST(Display, TheShareDrawnAndTheTimingsStayAsTheyAre) {
		const auto window = shown(DisplayMode::Windowed, 1600, 900, 0.5f, false);
		const auto full = shown(DisplayMode::Borderless, 2560, 1440, 1.f, true);
		const auto next = Render::displayToggled(shown(DisplayMode::Windowed, 1600, 900, 0.75f, false), window, full);
		EXPECT_EQ(next.mode, DisplayMode::Borderless);
		EXPECT_FLOAT_EQ(next.scale, 0.75f);
		EXPECT_FALSE(next.frameInfo);
	}
}
