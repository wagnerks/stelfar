#include <algorithm>
#include <array>
#include <cmath>
#include <random>
#include <vector>

#include <gtest/gtest.h>

#include "renderModule/PictureMeasure.h"

// What a far form strays by, measured the one way for every form (PictureMeasure): pictures alike stray by nothing; an
// edge moved strays by as much, whatever the share, no less than half of it where the squares' grid parts it and never
// more; a speck by its size; faint noise by less than a texel; the colour as the cover; and the most of several pictures
// is the most of each.
namespace SFE::PictureMeasureTests {
	using namespace Render::PictureMeasure;
	constexpr uint32_t kSide = 256;

	struct Picture {
		std::vector<float> texels = std::vector<float>(size_t{ kSide } * kSide * 4, 0.f);
		float& at(const uint32_t x, const uint32_t y, const uint32_t channel) { return texels[(size_t{ y } * kSide + x) * 4 + channel]; }
	};

	float strays(const Picture& p, const float share = 0.25f) {
		std::array<float, kScales> most{};
		gather(p.texels, kSide, most);
		return straysBy(most, 1.f, share);
	}

	TEST(PictureMeasure, PicturesAlikeStrayByNothing) {
		EXPECT_EQ(strays(Picture{}), 0.f);
	}

	TEST(PictureMeasure, AnEdgeMovedStraysByAsMuch) {
		for (const float share : { 0.1f, 0.25f, 0.5f }) {
			for (const uint32_t moved : { 1u, 2u, 3u, 5u, 8u, 13u, 32u }) {
				for (uint32_t from = 60; from < 100; from += 3) {
					Picture p;
					for (uint32_t y = 0; y < kSide; ++y) {
						for (uint32_t x = from; x < from + moved; ++x) {
							p.at(x, y, 0) = 1.f;
						}
					}
					const float s = strays(p, share);
					EXPECT_GE(s, 0.5f * static_cast<float>(moved) - 1e-4f) << moved << " from " << from << ", share " << share;
					EXPECT_LE(s, static_cast<float>(moved) + 1e-4f) << moved << " from " << from << ", share " << share;
				}
			}
		}
	}

	TEST(PictureMeasure, ASpeckStraysByItsSize) {
		for (const uint32_t size : { 1u, 2u, 4u, 8u }) {
			Picture p;
			for (uint32_t y = 64; y < 64 + size; ++y) {
				for (uint32_t x = 32; x < 32 + size; ++x) {
					p.at(x, y, 2) = -0.8f;
				}
			}
			EXPECT_NEAR(strays(p), 0.8f * static_cast<float>(size), 1e-4f) << size;
		}
	}

	TEST(PictureMeasure, FaintNoiseStraysByLessThanATexel) {
		std::mt19937 rng(5);
		std::uniform_real_distribution<float> noise(-0.2f, 0.2f);
		Picture p;
		for (float& t : p.texels) {
			t = noise(rng);
		}
		EXPECT_LE(strays(p), 0.2f + 1e-5f);
	}

	TEST(PictureMeasure, SeveralPicturesGatherTheirMost) {
		Picture a;
		Picture b;
		a.at(3, 3, 1) = 0.6f;
		for (uint32_t y = 0; y < 4; ++y) {
			for (uint32_t x = 0; x < 4; ++x) {
				b.at(100 + x, 100 + y, 3) = 1.f;
			}
		}
		std::array<float, kScales> both{};
		gather(a.texels, kSide, both);
		gather(b.texels, kSide, both);
		std::array<float, kScales> one{};
		gather(b.texels, kSide, one);
		EXPECT_EQ(straysBy(both, 1.f, 0.25f), straysBy(one, 1.f, 0.25f));
		EXPECT_FLOAT_EQ(straysBy(both, 0.5f, 0.25f), 2.f) << "a texel half as wide strays half as far";
	}
}
