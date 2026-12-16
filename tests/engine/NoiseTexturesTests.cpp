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

	// The periodic slope map: slopes either way about level, the steepest 0.5% held at the ends, b and a 1, wrapping.
	TEST(NoiseTextures, PeriodicSlopesAreLevelOnAverageAndWrap) {
		const auto ripple = timed("periodic slopes", 512u, [] { return NoiseTextures::periodicSlopes(512, 4.0, 0.03, 0.5, 220, 6112026); });
		constexpr uint32_t n = 512u;
		ASSERT_EQ(ripple.size(), static_cast<size_t>(n) * n * 4);
		for (int c = 0; c < 2; ++c) {
			EXPECT_NEAR(shareUpTo(ripple, c, 127), 0.5, 0.03) << "channel " << c;
			EXPECT_LT(shareUpTo(ripple, c, 0) + 1.0 - shareUpTo(ripple, c, 254), 0.01) << "channel " << c;
			expectWraps({ ripple, n, c }, "periodic slopes");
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
