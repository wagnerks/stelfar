#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/FontBytes.h"
#include "assetsModule/SdfFont.h"
#include "core/FileSystem.h"
#include "renderModule/NoiseTextures.h"

namespace SFE::EngineTests {
	namespace NoiseTextures = Render::NoiseTextures;
	namespace {
		using Texels = std::vector<uint8_t>;

		// One channel of a `side` x `side` slice (z = 0) of RGBA8 texels.
		struct Slice {
			const Texels& texels;
			uint32_t side;
			int channel;
			int at(const uint32_t x, const uint32_t y) const { return texels[(static_cast<size_t>(y) * side + x) * 4 + channel]; }
		};

		// How far apart, on average, two rows of the slice are: `a` and `b`.
		double rowsApart(const Slice& s, const uint32_t a, const uint32_t b) {
			double total = 0.0;
			for (uint32_t x = 0; x < s.side; ++x) {
				total += std::abs(s.at(x, a) - s.at(x, b));
			}
			return total / s.side;
		}

		// And two columns.
		double columnsApart(const Slice& s, const uint32_t a, const uint32_t b) {
			double total = 0.0;
			for (uint32_t y = 0; y < s.side; ++y) {
				total += std::abs(s.at(a, y) - s.at(b, y));
			}
			return total / s.side;
		}

		// Seamless: the last row runs into the first as smoothly as the first into the second, and so the columns.
		void expectWraps(const Slice& s, const char* what) {
			const double inside = (rowsApart(s, 0, 1) + columnsApart(s, 0, 1)) * 0.5;
			EXPECT_LT(rowsApart(s, s.side - 1, 0), inside * 1.6 + 1.0) << what << " channel " << s.channel << ": a seam across";
			EXPECT_LT(columnsApart(s, s.side - 1, 0), inside * 1.6 + 1.0) << what << " channel " << s.channel << ": a seam down";
		}

		// The share of a channel's texels at or below `value`.
		double shareUpTo(const Texels& texels, const int channel, const int value) {
			size_t count = 0;
			for (size_t i = channel; i < texels.size(); i += 4) {
				count += texels[i] <= value;
			}
			return static_cast<double>(count) / static_cast<double>(texels.size() / 4);
		}

		// Made, timed, and its first `side`^2 slice left in the tests' root (noise/<what>.rgba, RGBA8 rows from the top) to
		// look at.
		template <class F>
		Texels timed(const char* what, const uint32_t side, F make) {
			const auto from = std::chrono::steady_clock::now();
			auto texels = make();
			std::printf("%s made in %.0f ms\n", what, std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count());
			const auto dir = FileSystem::root() / "noise";
			std::filesystem::create_directories(dir);
			std::ofstream(dir / (std::string(what) + ".rgba"), std::ios::binary).write(reinterpret_cast<const char*>(texels.data()),
				static_cast<std::streamsize>((std::min)(texels.size(), static_cast<size_t>(side) * side * 4)));
			return texels;
		}
	}

	// The volumes the clouds are carved from: their size, each channel spread over the whole 0..1, and wrapping.
	TEST(NoiseTextures, TheCloudVolumesFillTheirRangeAndWrap) {
		const auto shape = timed("cloud shape", NoiseTextures::kCloudShapeSide, NoiseTextures::cloudShape);
		constexpr uint32_t n = NoiseTextures::kCloudShapeSide;
		ASSERT_EQ(shape.size(), static_cast<size_t>(n) * n * n * 4);
		for (int c = 0; c < 4; ++c) {
			EXPECT_NEAR(shareUpTo(shape, c, 0), 0.005, 0.004) << "channel " << c;
			EXPECT_NEAR(1.0 - shareUpTo(shape, c, 254), 0.005, 0.004) << "channel " << c;
			expectWraps({ shape, n, c }, "cloud shape");
		}
		const auto detail = timed("cloud detail", NoiseTextures::kCloudDetailSide, NoiseTextures::cloudDetail);
		constexpr uint32_t d = NoiseTextures::kCloudDetailSide;
		ASSERT_EQ(detail.size(), static_cast<size_t>(d) * d * d * 4);
		for (int c = 0; c < 3; ++c) {
			expectWraps({ detail, d, c }, "cloud detail");
		}
		EXPECT_EQ(shareUpTo(detail, 3, 254), 0.0) << "the detail's alpha is 1";
		EXPECT_EQ(detail, NoiseTextures::cloudDetail()) << "made the same twice";
	}

	TEST(NoiseTextures, TheCloudWeatherFillsItsRangeAndWraps) {
		const auto weather = timed("cloud weather", NoiseTextures::kCloudWeatherSide, NoiseTextures::cloudWeather);
		constexpr uint32_t n = NoiseTextures::kCloudWeatherSide;
		ASSERT_EQ(weather.size(), static_cast<size_t>(n) * n * 4);
		for (int c = 0; c < 3; ++c) {
			EXPECT_NEAR(shareUpTo(weather, c, 0), 0.005, 0.004) << "channel " << c;
			expectWraps({ weather, n, c }, "cloud weather");
		}
	}

	// The cloud layer: where the clouds are flattened, so a threshold on it is the share of sky left clear; the lumps over
	// the whole 0..1; the billows' solid laid out in its slices, the rest of the alpha 1.
	TEST(NoiseTextures, TheCloudLayersCoverIsFlatAndItWraps) {
		const auto layer = timed("cloud layer", NoiseTextures::kCloudLayerSide, NoiseTextures::cloudLayer);
		constexpr uint32_t n = NoiseTextures::kCloudLayerSide;
		ASSERT_EQ(layer.size(), static_cast<size_t>(n) * n * 4);
		for (const int value : { 63, 127, 191 }) {
			EXPECT_NEAR(shareUpTo(layer, 0, value), (value + 1) / 256.0, 0.01) << "the cover's share up to " << value;
		}
		EXPECT_LE(shareUpTo(layer, 1, 0), 0.01);
		EXPECT_GT(1.0 - shareUpTo(layer, 1, 254), 0.0);
		for (int c = 0; c < 3; ++c) {
			expectWraps({ layer, n, c }, "cloud layer");
		}
		// The solid's 128 slices of 128 texels, 16 to a row: eight rows from the top, the alpha 1 under them.
		const Slice alpha{ layer, n, 3 };
		int least = 255;
		for (uint32_t y = 0; y < 1024; ++y) {
			for (uint32_t x = 0; x < n; ++x) {
				least = (std::min)(least, alpha.at(x, y));
			}
		}
		EXPECT_EQ(least, 0);
		for (uint32_t y = 1024; y < n; y += 97) {
			EXPECT_EQ(alpha.at(y % n, y), 255);
		}
		// A slice's border is its far side: the texel left of its first column is its last.
		EXPECT_EQ(alpha.at(0, 5), alpha.at(126, 5));
		EXPECT_EQ(alpha.at(127, 5), alpha.at(1, 5));
	}

	// The water's fine ripple: slopes either way about level, the steepest 0.5% held at the ends, b and a 1, wrapping.
	TEST(NoiseTextures, TheWaterRippleIsLevelOnAverageAndWraps) {
		const auto ripple = timed("water ripple", NoiseTextures::kWaterRippleSide, NoiseTextures::waterRipple);
		constexpr uint32_t n = NoiseTextures::kWaterRippleSide;
		ASSERT_EQ(ripple.size(), static_cast<size_t>(n) * n * 4);
		for (int c = 0; c < 2; ++c) {
			EXPECT_NEAR(shareUpTo(ripple, c, 127), 0.5, 0.03) << "channel " << c;
			EXPECT_LT(shareUpTo(ripple, c, 0) + 1.0 - shareUpTo(ripple, c, 254), 0.01) << "channel " << c;
			expectWraps({ ripple, n, c }, "water ripple");
		}
		EXPECT_EQ(shareUpTo(ripple, 2, 254), 0.0);
		EXPECT_EQ(shareUpTo(ripple, 3, 254), 0.0);
	}

	// The engine's own font is in its code: a TrueType file's bytes.
	TEST(BuiltInFont, IsATrueTypeFilesBytes) {
		const auto bytes = Fonts::bytes(Fonts::kBuiltIn);
		ASSERT_GT(bytes.size(), 10000u);
		EXPECT_EQ(bytes.substr(0, 4), std::string("\0\1\0\0", 4));
		// And FreeType draws its glyphs, as text on a model is drawn where the application names no font of its own.
		EXPECT_NE(::AssetsModule::SdfFont::get(Fonts::kBuiltIn, U"Ab1"), nullptr);
	}
}
