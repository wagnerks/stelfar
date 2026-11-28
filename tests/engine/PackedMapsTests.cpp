#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <filesystem>
#include <vector>

#include "assetsModule/PackedMaps.h"
#include "assetsModule/TextureHandler.h"
#include "renderModule/FrameCapture.h"

namespace {
	// Texels each of a different red, green, blue and alpha.
	std::vector<unsigned char> texels() {
		return { 10, 20, 30, 40, 50, 60, 70, 80, 200, 150, 100, 0 };
	}

	float unit(const unsigned char v) {
		return static_cast<float>(v) / 255.f * 2.f - 1.f;
	}
}

TEST(PackedMaps, OneChannelIsAGreyMapInRedGreenAndBlue) {
	auto rgba = texels();
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), 3, "b"));
	EXPECT_EQ(rgba, (std::vector<unsigned char>{ 30, 30, 30, 255, 70, 70, 70, 255, 100, 100, 100, 255 }));
	rgba = texels();
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), 3, "a"));
	EXPECT_EQ(rgba, (std::vector<unsigned char>{ 40, 40, 40, 255, 80, 80, 80, 255, 0, 0, 0, 255 }));
}

TEST(PackedMaps, TwoChannelsAreANormalsXAndYWithItsZMadeAgain) {
	// Every x and y inside the unit disc, in steps of a few levels: they stay as they were, and the vector is a unit one
	// pointing out of the surface, to what a byte holds.
	std::vector<unsigned char> rgba;
	for (int x = 0; x < 256; x += 5) {
		for (int y = 0; y < 256; y += 5) {
			rgba.insert(rgba.end(), { 0, static_cast<unsigned char>(y), 99, static_cast<unsigned char>(x) });
		}
	}
	const auto packed = rgba;
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), rgba.size() / 4, "ag"));
	size_t inside = 0;
	for (size_t t = 0; t < rgba.size() / 4; ++t) {
		const unsigned char* px = rgba.data() + t * 4;
		const unsigned char* was = packed.data() + t * 4;
		ASSERT_EQ(px[0], was[3]) << "x from alpha";
		ASSERT_EQ(px[1], was[1]) << "y from green";
		EXPECT_EQ(px[3], 255);
		const float x = unit(px[0]);
		const float y = unit(px[1]);
		const float z = unit(px[2]);
		EXPECT_GE(z, -0.5f / 127.5f);
		if (x * x + y * y <= 1.f) {
			++inside;
			EXPECT_NEAR(std::sqrt(x * x + y * y + z * z), 1.f, 1.f / 127.5f) << "x " << int(px[0]) << " y " << int(px[1]) << " z " << int(px[2]);
		}
		else {
			EXPECT_NEAR(z, 0.f, 1.f / 127.5f) << "a slope past upright lies flat along the surface";
		}
	}
	EXPECT_GT(inside, 1000u);

	std::vector<unsigned char> flat{ 128, 128, 0, 0 };
	ASSERT_TRUE(AssetsModule::unpackChannels(flat.data(), 1, "rg"));
	EXPECT_EQ(flat, (std::vector<unsigned char>{ 128, 128, 255, 255 })) << "a flat normal points straight out";
}

TEST(PackedMaps, ThreeAreRedGreenAndBlueAndFourAllOfThem) {
	auto rgba = texels();
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), 3, "bgr"));
	EXPECT_EQ(rgba, (std::vector<unsigned char>{ 30, 20, 10, 255, 70, 60, 50, 255, 100, 150, 200, 255 }));
	rgba = texels();
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), 3, "abgr"));
	EXPECT_EQ(rgba, (std::vector<unsigned char>{ 40, 30, 20, 10, 80, 70, 60, 50, 0, 100, 150, 200 }));
	rgba = texels();
	ASSERT_TRUE(AssetsModule::unpackChannels(rgba.data(), 3, "rgba"));
	EXPECT_EQ(rgba, texels()) << "the image as it is";
}

TEST(PackedMaps, WhatNamesNoMapLeavesThePixelsAsTheyWere) {
	for (const char* channels : { "", "rgbar", "xy", "R", "r g" }) {
		auto rgba = texels();
		EXPECT_FALSE(AssetsModule::unpackChannels(rgba.data(), 3, channels)) << "'" << channels << "'";
		EXPECT_EQ(rgba, texels()) << "'" << channels << "'";
	}
}

// The texture of a map packed in a file: one for the file and its channels, asked for again; another once the file is
// written again; none for channels that are no map's.
TEST(PackedMaps, AFilesMapIsATextureOfItsOwnReadAgainOnceTheFileIsWritten) {
	const auto path = (std::filesystem::temp_directory_path() / "sfe_packed_maps.png").string();
	std::vector<uint8_t> rgba(4 * 4 * 4, 0);
	for (size_t i = 0; i < rgba.size(); ++i) {
		rgba[i] = static_cast<uint8_t>(i * 3);
	}
	ASSERT_TRUE(SFE::Render::writePng(path, rgba, 4, 4));

	auto* normal = AssetsModule::unpackedTexture(path, "rg");
	ASSERT_TRUE(normal->isValid());
	EXPECT_FALSE(normal->hasAlpha) << "the file's alpha is not the map's";
	EXPECT_EQ(AssetsModule::unpackedTexture(path, "rg"), normal);
	auto* grey = AssetsModule::unpackedTexture(path, "a");
	ASSERT_TRUE(grey->isValid());
	EXPECT_NE(grey, normal);
	EXPECT_NE(AssetsModule::unpackedTexture(path, "rgba"), normal);
	EXPECT_TRUE(AssetsModule::unpackedTexture(path, "rgba")->hasAlpha);
	EXPECT_FALSE(AssetsModule::unpackedTexture(path, "q")->isValid());
	EXPECT_FALSE(AssetsModule::unpackedTexture(path + ".missing", "rg")->isValid());

	ASSERT_TRUE(SFE::Render::writePng(path, rgba, 4, 4));
	std::filesystem::last_write_time(path, std::filesystem::last_write_time(path) + std::chrono::seconds(2));
	auto* again = AssetsModule::unpackedTexture(path, "rg");
	ASSERT_TRUE(again->isValid());
	EXPECT_NE(again, normal) << "the file written since was not read again";

	std::error_code error;
	std::filesystem::remove(path, error);
}
