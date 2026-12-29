#include <gtest/gtest.h>

#include <cmath>
#include <filesystem>
#include <random>

#include "assetsModule/TextureHandler.h"
#include "multithreading/Tasks.h"
#include "renderModule/FrameCapture.h"

namespace {
	// A picture written and read back: its pixels as read, and the file's size.
	std::vector<unsigned char> roundTrip(const std::vector<uint8_t>& rgba, int width, int height, size_t& bytes, const char* name) {
		const auto path = (std::filesystem::temp_directory_path() / name).string();
		EXPECT_TRUE(SFE::Render::writePng(path, rgba, width, height));
		bytes = static_cast<size_t>(std::filesystem::file_size(path));
		int w = 0;
		int h = 0;
		auto read = AssetsModule::TextureHandler::readPixels(path, w, h);
		std::error_code error;
		std::filesystem::remove(path, error);
		EXPECT_EQ(w, width);
		EXPECT_EQ(h, height);
		return read;
	}

	// A picture with smooth gradients, a few hard edges, noise and long runs: what a frame is like.
	std::vector<uint8_t> picture(int width, int height, bool alpha) {
		std::mt19937 random(7);
		std::uniform_int_distribution<int> grain(0, 6);
		std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4);
		for (int y = 0; y < height; ++y) {
			for (int x = 0; x < width; ++x) {
				auto* p = rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
				const bool sky = y < height / 3;
				p[0] = static_cast<uint8_t>(sky ? 90 + y / 4 : (x * 255) / width);
				p[1] = static_cast<uint8_t>(sky ? 140 : 120 + grain(random) + ((x / 16 + y / 16) % 2) * 40);
				p[2] = static_cast<uint8_t>(sky ? 230 : 60 + (y * 100) / height);
				p[3] = static_cast<uint8_t>(alpha ? (x + y) % 256 : 255);
			}
		}
		return rgba;
	}
}

TEST(Png, AnOpaquePictureReadsBackAsItWasAndSmallerThanItsPixels) {
	const int width = 320;
	const int height = 200;
	const auto rgba = picture(width, height, false);
	size_t bytes = 0;
	const auto read = roundTrip(rgba, width, height, bytes, "sfe_png_opaque.png");
	ASSERT_EQ(read.size(), rgba.size());
	EXPECT_EQ(read, std::vector<unsigned char>(rgba.begin(), rgba.end()));
	EXPECT_LT(bytes, rgba.size() / 3) << "its colours alone, deflated: well under even the RGB bytes";
}

TEST(Png, ItsAlphaIsKeptWhereThereIsAny) {
	const int width = 97; // an odd row length, across every filter
	const int height = 61;
	const auto rgba = picture(width, height, true);
	size_t bytes = 0;
	const auto read = roundTrip(rgba, width, height, bytes, "sfe_png_alpha.png");
	EXPECT_EQ(read, std::vector<unsigned char>(rgba.begin(), rgba.end()));
}

TEST(Png, LongRunsAndFarRepeatsComeBackWhole) {
	// One colour all over, then rows repeated from far back in the window: the longest matches and distances.
	const int width = 1500;
	const int height = 40;
	std::vector<uint8_t> rgba(static_cast<size_t>(width) * height * 4, 255);
	std::mt19937 random(3);
	for (int y = 20; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			auto* p = rgba.data() + (static_cast<size_t>(y) * width + x) * 4;
			p[0] = static_cast<uint8_t>(random() & 0xFF);
			p[1] = static_cast<uint8_t>(y % 3 ? (x * 7) & 0xFF : random() & 0xFF);
			p[2] = 30;
		}
	}
	size_t bytes = 0;
	const auto read = roundTrip(rgba, width, height, bytes, "sfe_png_runs.png");
	EXPECT_EQ(read, std::vector<unsigned char>(rgba.begin(), rgba.end()));
}

TEST(Png, EncodedOnSeveralThreadsAtOnceItIsTheSame) {
	const auto rgba = picture(320, 200, false);
	const auto alone = SFE::Render::encodePng(rgba, 320, 200);
	ASSERT_FALSE(alone.empty());
	std::vector<std::vector<uint8_t>> all(8);
	SFE::Tasks::forEach(all.size(), [&](const size_t i) { all[i] = SFE::Render::encodePng(rgba, 320, 200); }, 1);
	for (const auto& one : all) {
		EXPECT_EQ(one, alone);
	}
	EXPECT_TRUE(SFE::Render::encodePng(rgba, 320, 201).empty()) << "fewer pixels than it is to be of";
}
