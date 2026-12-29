#include <gtest/gtest.h>

#include <filesystem>
#include <fstream>

#include "renderModule/VideoFrames.h"
#include "renderModule/VideoRecorder.h"

using namespace SFE::Render;

TEST(VideoFrames, AtTheGamesOwnPaceItPlaysAtRealSpeed) {
	// Drawn at 60 a second into a video of 30: every other frame drawn is one of the video's.
	VideoFrames::Clock clock{ 30.0 };
	uint32_t total = 0;
	for (int i = 0; i < 120; ++i) {
		total += VideoFrames::due(clock, 1.0 / 60.0);
	}
	EXPECT_EQ(total, 60u) << "two seconds drawn, two seconds of video";
	// Drawn slowly (5 a second), each picture fills the video's frames its time stands for.
	VideoFrames::Clock slow{ 30.0 };
	EXPECT_EQ(VideoFrames::due(slow, 0.0), 1u);
	EXPECT_EQ(VideoFrames::due(slow, 0.2), 6u);
	EXPECT_EQ(VideoFrames::due(slow, 0.2), 6u);
}

TEST(VideoFrames, ItsSizeIsEvenAndNoBiggerThanThePicture) {
	int w = 0, h = 0;
	VideoFrames::sizeOf(1919, 1081, 0.5f, w, h);
	EXPECT_EQ(w % 2, 0);
	EXPECT_EQ(h % 2, 0);
	EXPECT_NEAR(w, 960, 1);
	EXPECT_NEAR(h, 540, 1);
	VideoFrames::sizeOf(641, 361, 3.f, w, h);
	EXPECT_EQ(w, 640);
	EXPECT_EQ(h, 360);
}

TEST(VideoFrames, ShrunkEachPixelIsTheMeanOfThoseUnderItInTheEncodersOrder) {
	// 4 by 2, RGBA: the left half red, the right half blue; shrunk to 2 by 1.
	std::vector<uint8_t> rgba;
	for (int y = 0; y < 2; ++y) {
		for (int x = 0; x < 4; ++x) {
			const bool left = x < 2;
			rgba.insert(rgba.end(), { static_cast<uint8_t>(left ? 200 : 0), 0, static_cast<uint8_t>(left ? 0 : 100), 255 });
		}
	}
	std::vector<uint8_t> bgrx;
	VideoFrames::shrink(rgba, 4, 2, 2, 1, bgrx);
	ASSERT_EQ(bgrx.size(), 8u);
	EXPECT_EQ(bgrx[0], 0);   // B
	EXPECT_EQ(bgrx[2], 200); // R
	EXPECT_EQ(bgrx[4], 100); // B
	EXPECT_EQ(bgrx[6], 0);   // R
	EXPECT_EQ(bgrx[3], 255);
}

#ifdef _WIN32
TEST(VideoFile, WritesAnMp4OfTheFramesGiven) {
	const auto path = (std::filesystem::temp_directory_path() / "sfe_video_test.mp4").string();
	VideoFile file;
	const bool opened = file.open(path, 320, 180, 30.0, 1500);
	if (!opened && file.error() == "this Windows has no Media Foundation") {
		GTEST_SKIP() << file.error();
	}
	ASSERT_TRUE(opened) << file.error();
	std::vector<uint8_t> frame(320u * 180u * 4u);
	for (int i = 0; i < 30; ++i) {
		// A bar sweeping across, the top half red and the bottom blue.
		for (int y = 0; y < 180; ++y) {
			for (int x = 0; x < 320; ++x) {
				uint8_t* p = frame.data() + (static_cast<size_t>(y) * 320u + static_cast<size_t>(x)) * 4u;
				const bool bar = x / 10 == i;
				p[0] = y < 90 ? 0 : 220;
				p[1] = bar ? 255 : 0;
				p[2] = y < 90 ? 220 : 0;
				p[3] = 255;
			}
		}
		ASSERT_TRUE(file.write(frame, i == 29 ? 2u : 1u)) << file.error();
	}
	EXPECT_EQ(file.frames(), 31u);
	ASSERT_TRUE(file.close()) << file.error();
	std::error_code ec;
	EXPECT_GT(std::filesystem::file_size(path, ec), 1000u);
	std::ifstream in(path, std::ios::binary);
	char head[12] = {};
	in.read(head, sizeof(head));
	EXPECT_EQ(std::string(head + 4, 4), "ftyp") << "an MP4";
}

TEST(VideoFile, AnOddSizeIsTurnedDown) {
	VideoFile file;
	EXPECT_FALSE(file.open((std::filesystem::temp_directory_path() / "sfe_video_odd.mp4").string(), 321, 180, 30.0, 1000));
}
#endif
