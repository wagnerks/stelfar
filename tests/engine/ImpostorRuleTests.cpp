#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <random>
#include <string>

#include <gtest/gtest.h>

#include "core/FileSystem.h"
#include "renderModule/ImpostorRule.h"
#include "renderModule/ImpostorShare.h"
#include "rhi/SpirvCompiler.h"

// A shape's impostor as the GPU takes it (sfe_impostor.glsl): a direction goes to its place on the frames' grid and back;
// it falls between three frames whose weights sum to one, all of it on a frame where it is one; the ways it is measured
// from lie as far from the frames as any; a frame's axes are square to it; what an impostor strays by is a texel of its
// frames or what it was measured to stray by, whichever is more, a smaller place's texels coarser; a place and a walk's
// word go there and back, the word ordered finest first, then nearest; and the text is GLSL as well as C++.
namespace SFE::ImpostorRuleTests {
	using namespace Render::ImpostorRule;

	struct Dir {
		float x = 0.f;
		float y = 0.f;
		float z = 0.f;
	};

	Dir normalized(const Dir d) {
		const float size = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
		return { d.x / size, d.y / size, d.z / size };
	}

	float angle(const Dir a, const Dir b) {
		return std::acos(std::clamp(a.x * b.x + a.y * b.y + a.z * b.z, -1.f, 1.f));
	}

	// Directions over the sphere, or its upper half.
	std::vector<Dir> directions(const bool hemi, const size_t count, const uint32_t seed) {
		std::mt19937 rng(seed);
		std::normal_distribution<float> n(0.f, 1.f);
		std::vector<Dir> out;
		while (out.size() < count) {
			Dir d{ n(rng), n(rng), n(rng) };
			if (hemi) {
				d.y = std::fabs(d.y);
			}
			if (d.x * d.x + d.y * d.y + d.z * d.z > 1e-6f) {
				out.push_back(normalized(d));
			}
		}
		return out;
	}

	Dir frameWay(const uint32_t frame, const bool hemi) {
		Dir d;
		sfeImpostorDecode(sfeImpostorFramePlace(frame % kSfeImpostorFrames), sfeImpostorFramePlace(frame / kSfeImpostorFrames), hemi, d.x, d.y, d.z);
		return d;
	}

	TEST(ImpostorRule, ADirectionGoesToItsPlaceAndBack) {
		for (const bool hemi : { false, true }) {
			for (const Dir d : directions(hemi, 20000, hemi ? 3u : 4u)) {
				float u = 0.f;
				float v = 0.f;
				sfeImpostorEncode(d.x, d.y, d.z, hemi, u, v);
				EXPECT_GE(u, 0.f);
				EXPECT_LE(u, 1.f);
				EXPECT_GE(v, 0.f);
				EXPECT_LE(v, 1.f);
				Dir back;
				sfeImpostorDecode(u, v, hemi, back.x, back.y, back.z);
				EXPECT_LT(angle(d, back), 1e-3f) << (hemi ? "hemi" : "full") << " " << d.x << " " << d.y << " " << d.z;
			}
		}
	}

	// A hemi impostor has nothing below the horizon: a way under it is taken as the horizon's.
	TEST(ImpostorRule, AHemiImpostorTakesBelowTheHorizonAsTheHorizon) {
		for (const Dir d : directions(false, 2000, 7)) {
			if (d.y >= 0.f) {
				continue;
			}
			float u = 0.f;
			float v = 0.f;
			sfeImpostorEncode(d.x, d.y, d.z, true, u, v);
			float hu = 0.f;
			float hv = 0.f;
			sfeImpostorEncode(d.x, 0.f, d.z, true, hu, hv);
			EXPECT_NEAR(u, hu, 1e-6f);
			EXPECT_NEAR(v, hv, 1e-6f);
		}
	}

	// How far a direction lies from the frames it is drawn from, each by its weight.
	float fromItsFrames(const Dir d, const bool hemi) {
		float u = 0.f;
		float v = 0.f;
		sfeImpostorEncode(d.x, d.y, d.z, hemi, u, v);
		uint f[3]{};
		float w[3]{};
		sfeImpostorFramesAt(u, v, f[0], f[1], f[2], w[0], w[1], w[2]);
		float far = 0.f;
		for (int k = 0; k < 3; ++k) {
			far += w[k] * angle(d, frameWay(f[k], hemi));
		}
		return far;
	}

	// The three frames a direction falls between: their weights none below 0 and summing to one.
	TEST(ImpostorRule, ADirectionFallsBetweenThreeFrames) {
		for (const bool hemi : { false, true }) {
			for (const Dir d : directions(hemi, 40000, hemi ? 11u : 12u)) {
				float u = 0.f;
				float v = 0.f;
				sfeImpostorEncode(d.x, d.y, d.z, hemi, u, v);
				uint f[3]{};
				float w[3]{};
				sfeImpostorFramesAt(u, v, f[0], f[1], f[2], w[0], w[1], w[2]);
				float sum = 0.f;
				for (int k = 0; k < 3; ++k) {
					EXPECT_LT(f[k], kSfeImpostorFrames * kSfeImpostorFrames);
					EXPECT_GE(w[k], -1e-6f);
					sum += w[k];
				}
				EXPECT_NEAR(sum, 1.f, 1e-5f);
			}
		}
	}

	// The ways an impostor is measured from: one in the middle of each cell of the grid, between the frames at its low
	// corner and its high by half each; and no way over the sphere lies further from the frames it is drawn from than the
	// furthest of them does, but for a hair (a picture's stray grows with that, so the measure misses none of it).
	TEST(ImpostorRule, TheWaysMeasuredFromAreTheFurthestFromTheFrames) {
		EXPECT_EQ(kSfeImpostorTests, (kSfeImpostorFrames - 1u) * (kSfeImpostorFrames - 1u));
		for (const bool hemi : { false, true }) {
			float tests = 0.f;
			for (uint t = 0; t < kSfeImpostorTests; ++t) {
				const uint i = t % (kSfeImpostorFrames - 1u);
				const uint j = t / (kSfeImpostorFrames - 1u);
				const float u = sfeImpostorTestPlace(i);
				const float v = sfeImpostorTestPlace(j);
				EXPECT_GT(u, sfeImpostorFramePlace(i));
				EXPECT_LT(u, sfeImpostorFramePlace(i + 1u));
				uint f[3]{};
				float w[3]{};
				sfeImpostorFramesAt(u, v, f[0], f[1], f[2], w[0], w[1], w[2]);
				EXPECT_EQ(f[0], i + j * kSfeImpostorFrames);
				EXPECT_EQ(f[2], i + 1u + (j + 1u) * kSfeImpostorFrames);
				EXPECT_NEAR(w[0], 0.5f, 1e-5f);
				EXPECT_NEAR(w[1], 0.f, 1e-5f);
				EXPECT_NEAR(w[2], 0.5f, 1e-5f);
				Dir d;
				sfeImpostorDecode(u, v, hemi, d.x, d.y, d.z);
				tests = (std::max)(tests, fromItsFrames(d, hemi));
			}
			float worst = 0.f;
			for (const Dir d : directions(hemi, 200000, hemi ? 11u : 12u)) {
				worst = (std::max)(worst, fromItsFrames(d, hemi));
			}
			EXPECT_LE(worst, tests * 1.01f) << (hemi ? "hemi" : "full");
			std::printf("%s: the furthest way from its frames %.4f, the furthest measured from %.4f\n", hemi ? "hemi" : "full", worst, tests);
		}
	}

	// On a frame's own way, all of it is that frame.
	TEST(ImpostorRule, AFramesOwnWayIsAllOfIt) {
		for (const bool hemi : { false, true }) {
			for (uint32_t frame = 0; frame < kSfeImpostorFrames * kSfeImpostorFrames; ++frame) {
				const float u = sfeImpostorFramePlace(frame % kSfeImpostorFrames);
				const float v = sfeImpostorFramePlace(frame / kSfeImpostorFrames);
				uint f[3]{};
				float w[3]{};
				sfeImpostorFramesAt(u, v, f[0], f[1], f[2], w[0], w[1], w[2]);
				float own = 0.f;
				for (int k = 0; k < 3; ++k) {
					own += f[k] == frame ? w[k] : 0.f;
				}
				EXPECT_NEAR(own, 1.f, 1e-5f) << "frame " << frame << (hemi ? " hemi" : " full");
			}
		}
	}

	// A frame's picture is laid across its way: right and up square to it and to each other, each of unit length.
	TEST(ImpostorRule, AFramesAxesAreSquareToItsWay) {
		for (const Dir d : directions(false, 5000, 21)) {
			Dir r;
			Dir u;
			sfeImpostorAxes(d.x, d.y, d.z, r.x, r.y, r.z, u.x, u.y, u.z);
			const auto dot = [](const Dir a, const Dir b) { return a.x * b.x + a.y * b.y + a.z * b.z; };
			EXPECT_NEAR(dot(r, r), 1.f, 1e-4f);
			EXPECT_NEAR(dot(u, u), 1.f, 1e-4f);
			EXPECT_NEAR(dot(r, d), 0.f, 1e-4f);
			EXPECT_NEAR(dot(u, d), 0.f, 1e-4f);
			EXPECT_NEAR(dot(r, u), 0.f, 1e-4f);
		}
		// Straight down and straight up too.
		for (const float y : { 1.f, -1.f }) {
			Dir r;
			Dir u;
			sfeImpostorAxes(0.f, y, 0.f, r.x, r.y, r.z, u.x, u.y, u.z);
			EXPECT_NEAR(r.x * r.x + r.y * r.y + r.z * r.z, 1.f, 1e-4f);
			EXPECT_NEAR(r.y, 0.f, 1e-4f);
			EXPECT_NEAR(u.y, 0.f, 1e-4f);
		}
	}

	// What an impostor strays by: a texel of its frames at their finest, or what it was measured to stray by, whichever is
	// more; and it shows within the threshold as a voxel's error does.
	TEST(ImpostorRule, AnImpostorStraysByATexelOrWhatItWasMeasuredBy) {
		const float r = 10.f;
		const float texel = 2.f * r / static_cast<float>(kSfeImpostorTexels);
		EXPECT_FLOAT_EQ(sfeImpostorError(r, 0.f), texel);
		EXPECT_FLOAT_EQ(sfeImpostorError(r, texel * 0.5f), texel);
		EXPECT_FLOAT_EQ(sfeImpostorError(r, 1.f), 1.f);
		EXPECT_FLOAT_EQ(sfeImpostorError(2.f * r, 0.f), 2.f * sfeImpostorError(r, 0.f));
		EXPECT_TRUE(sfeImpostorShows(1.f, 2.f));
		EXPECT_TRUE(sfeImpostorShows(2.f, 2.f));
		EXPECT_FALSE(sfeImpostorShows(2.5f, 2.f));
	}

	// A smaller place's frames are coarser by its size, and stray by their texel or what was measured, whichever is more.
	TEST(ImpostorRule, ASmallerPlaceStraysByItsCoarserTexel) {
		const float r = 10.f;
		for (const float measured : { 0.f, 0.5f, 3.f }) {
			const float best = sfeImpostorError(r, measured);
			EXPECT_FLOAT_EQ(sfeImpostorErrorAt(best, r, 0u), best);
			for (uint size = 0; size < kSfeImpostorSizes; ++size) {
				const float texel = 2.f * r * static_cast<float>(1u << size) / static_cast<float>(kSfeImpostorTexels);
				EXPECT_FLOAT_EQ(sfeImpostorErrorAt(best, r, size), (std::max)(texel, best));
				if (size > 0) {
					EXPECT_GE(sfeImpostorErrorAt(best, r, size), sfeImpostorErrorAt(best, r, size - 1u));
				}
			}
		}
		// A sixteenth's frames still have a few texels at their coarsest level.
		EXPECT_GE((kSfeImpostorTexels >> (kSfeImpostorSizes - 1u)) >> (kSfeImpostorLevels - kSfeImpostorSizes), 4u);
		EXPECT_EQ(kSfeImpostorCells >> (kSfeImpostorSizes - 1u), 1u);
	}

	// A place, and a walk's word of a shape wanted, give back what they were made of; the word is the least for the finest
	// size, and among one size for the nearest, as atomicMin takes it.
	TEST(ImpostorRule, APlaceAndAWantedWordGoThereAndBack) {
		for (uint size = 0; size < kSfeImpostorSizes; ++size) {
			const uint side = kSfeImpostorCells >> size;
			for (uint y = 0; y < kSfeImpostorCells; y += side) {
				for (uint x = 0; x < kSfeImpostorCells; x += side) {
					const uint place = sfeImpostorPlace(size, x, y);
					EXPECT_EQ(sfeImpostorPlaceSize(place), size);
					EXPECT_EQ(sfeImpostorPlaceX(place), x);
					EXPECT_EQ(sfeImpostorPlaceY(place), y);
				}
			}
		}
		const auto bits = [](const float v) {
			uint out = 0;
			std::memcpy(&out, &v, sizeof(out));
			return out;
		};
		const auto depthOf = [](const uint word) {
			const uint b = sfeImpostorWantedDepthBits(word);
			float out = 0.f;
			std::memcpy(&out, &b, sizeof(out));
			return out;
		};
		for (const float depth : { 0.f, 0.5f, 12.f, 340.f, 1.0e6f }) {
			for (uint size = 0; size < kSfeImpostorSizes; ++size) {
				const uint word = sfeImpostorWanted(size, bits(depth));
				EXPECT_EQ(sfeImpostorWantedSize(word), size);
				EXPECT_NEAR(depthOf(word), depth, depth * 1e-5f);
				EXPECT_NE(word, 0xFFFFFFFFu);
			}
		}
		EXPECT_GE(sfeImpostorWantedSize(0xFFFFFFFFu), kSfeImpostorSizes) << "nothing told is no size";
		EXPECT_LT(sfeImpostorWanted(0u, bits(900.f)), sfeImpostorWanted(1u, bits(10.f))) << "the finest first";
		EXPECT_LT(sfeImpostorWanted(1u, bits(10.f)), sfeImpostorWanted(1u, bits(900.f))) << "then the nearest";
	}

	// The rule's text compiles as a compute shader, as the GPU will take it.
	TEST(ImpostorRule, TheTextIsGlslToo) {
		std::string rule;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_impostor.glsl", rule));
		const std::string source = "#version 450\nlayout(local_size_x = 1) in;\n" + rule + R"(
layout(set = 0, binding = 0, std430) buffer Out { float values[]; };
void main() {
    float u;
    float v;
    sfeImpostorEncode(values[0], values[1], values[2], values[3] > 0.5, u, v);
    float x;
    float y;
    float z;
    sfeImpostorDecode(u, v, values[3] > 0.5, x, y, z);
    uint f0;
    uint f1;
    uint f2;
    float w0;
    float w1;
    float w2;
    sfeImpostorFramesAt(u, v, f0, f1, f2, w0, w1, w2);
    float rx;
    float ry;
    float rz;
    float ux;
    float uy;
    float uz;
    sfeImpostorAxes(x, y, z, rx, ry, rz, ux, uy, uz);
    values[4] = float(f0 + f1 + f2) + w0 + w1 + w2 + rx + ry + rz + ux + uy + uz;
    values[5] = sfeImpostorError(values[6], values[7]) + sfeImpostorTestPlace(uint(values[3]));
    values[8] = sfeImpostorShows(values[9], values[10]) ? 1.0 : 0.0;
    values[11] = sfeImpostorErrorAt(values[5], values[6], 2u);
    uint place = sfeImpostorPlace(1u, 2u, 0u);
    uint word = sfeImpostorWanted(sfeImpostorPlaceSize(place) + sfeImpostorPlaceX(place) + sfeImpostorPlaceY(place), floatBitsToUint(values[12]));
    values[13] = uintBitsToFloat(sfeImpostorWantedDepthBits(word)) + float(sfeImpostorWantedSize(word));
}
)";
		EXPECT_FALSE(Render::compileSpirv(Render::ShaderStage::Compute, "impostor_rule_test", source, std::filesystem::path{}).empty());
	}
}

// The impostors' atlas shared out (ImpostorShare::share): while all fit, each shape has the place its nearest copies want
// and no finer; where they do not, the cells go where they save most drawing a cell -- a copy served saving what it costs
// drawn otherwise --, a shape's place made finer for its nearer copies only with room to spare; the room left makes places
// finer for the most pixels of the picture made as sharp as it a cell, as many sizes as that takes; a place made holds
// against a few copies more for another; and no more cells are given than there are, none to a shape for no copy.
namespace SFE::ImpostorShareTests {
	using namespace Render::ImpostorShare;

	Demand demand(const uint32_t whole, const uint32_t quarter, const uint32_t sixteenth, const uint32_t made = kSizes, const uint32_t weight = 1) {
		return Demand{ { whole, quarter, sixteenth }, weight, made };
	}
	// The same with its copies by the coarsest place as sharp as the picture.
	Demand sharp(Demand d, const uint32_t whole, const uint32_t quarter, const uint32_t sixteenth) {
		d.sharpAt = { whole, quarter, sixteenth };
		return d;
	}

	TEST(ImpostorShare, WhileAllFitEachHasThePlaceItsNearestCopiesWant) {
		const std::vector<Demand> demands{ demand(5, 0, 0), demand(0, 7, 0), demand(0, 0, 9), demand(0, 0, 0), demand(2, 0, 40) };
		EXPECT_EQ(share(demands, 37), (std::vector<uint32_t>{ 0, 1, 2, kSizes, 0 }));
	}

	// Room left over makes places finer as far as their copies are sharper for it -- as many sizes as that is --, the most
	// pixels made sharp a cell first; none finer than any copy is sharper for, and none for a shape given no place.
	TEST(ImpostorShare, RoomLeftMakesTheMostPixelsSharp) {
		const std::vector<Demand> demands{ demand(5, 0, 0), sharp(demand(0, 7, 0), 7, 0, 0), sharp(demand(0, 0, 9), 0, 9, 0),
			demand(0, 0, 0), sharp(demand(2, 0, 40), 2, 0, 40), sharp(demand(0, 0, 0), 4, 0, 0) };
		EXPECT_EQ(share(demands, 64), (std::vector<uint32_t>{ 0, 0, 1, kSizes, 0, kSizes }));
		// Sharp only at a whole layer: two sizes finer at once.
		EXPECT_EQ(share(std::vector<Demand>{ sharp(demand(0, 0, 9), 9, 0, 0) }, 64), (std::vector<uint32_t>{ 0 }));
		// No copy sharper for a finer place: as wanted, whatever the room.
		EXPECT_EQ(share(std::vector<Demand>{ sharp(demand(0, 0, 9), 0, 0, 9) }, 64), (std::vector<uint32_t>{ 2 }));
		EXPECT_EQ(share(std::vector<Demand>{ demand(0, 0, 9) }, 64), (std::vector<uint32_t>{ 2 }));
		// Room for one of the two only: the one whose cells make more pixels sharp.
		EXPECT_EQ(share(std::vector<Demand>{ sharp(demand(0, 0, 9), 0, 9, 0), sharp(demand(0, 0, 20), 0, 20, 0) }, 5),
			(std::vector<uint32_t>{ 2, 1 }));
	}

	// Pixels made sharp decide, not copies: two copies near, each a whole layer's frames across on the picture, against
	// twenty far off each a quarter's -- the quarter first for its cells, the whole layer once there is room for both.
	TEST(ImpostorShare, PixelsMadeSharpDecideNotCopies) {
		const std::vector<Demand> demands{ sharp(demand(0, 0, 2), 2, 0, 0), sharp(demand(0, 0, 20), 0, 20, 0) };
		EXPECT_EQ(share(demands, 17), (std::vector<uint32_t>{ 2, 1 }));
		EXPECT_EQ(share(demands, 20), (std::vector<uint32_t>{ 0, 1 }));
	}

	TEST(ImpostorShare, TheCellsGoWhereTheyServeMostCopiesACell) {
		// A layer's 16 cells: ten shapes wanted far off by 20 copies each serve more a cell than one wanted near by 100.
		std::vector<Demand> demands{ demand(100, 0, 0) };
		for (int i = 0; i < 10; ++i) {
			demands.push_back(sharp(demand(0, 0, 20), 0, 20, 0));
		}
		const auto shares = share(demands, 16);
		EXPECT_EQ(shares[0], kSizes);
		// The six cells left make two of them quarters.
		EXPECT_EQ(std::count(shares.begin() + 1, shares.end(), 2u), 8);
		EXPECT_EQ(std::count(shares.begin() + 1, shares.end(), 1u), 2);
		// A large tree 90 copies want near against a hundred small pieces 50 copies each want far off: what drawing them
		// otherwise costs decides, not how many they are.
		std::vector<Demand> mixed{ demand(90, 0, 0, kSizes, 2000) };
		for (int i = 0; i < 100; ++i) {
			mixed.push_back(demand(0, 0, 50, kSizes, 20));
		}
		const auto mixedShares = share(mixed, 32);
		EXPECT_EQ(mixedShares[0], 0u);
		EXPECT_EQ(std::count(mixedShares.begin() + 1, mixedShares.end(), 2u), 16);
		// One wanted near by a few and far off by many: a sixteenth (a quarter in the room left, its far copies sharp at it),
		// a whole layer only with room for it.
		EXPECT_EQ(share(std::vector<Demand>{ sharp(demand(10, 0, 50), 10, 50, 0) }, 8), (std::vector<uint32_t>{ 1 }));
		EXPECT_EQ(share(std::vector<Demand>{ sharp(demand(10, 0, 50), 10, 50, 0) }, 16), (std::vector<uint32_t>{ 0 }));
	}

	TEST(ImpostorShare, APlaceMadeHoldsAgainstAFewCopiesMore) {
		EXPECT_EQ(share(std::vector<Demand>{ demand(110, 0, 0), demand(100, 0, 0, 0) }, 16), (std::vector<uint32_t>{ kSizes, 0 }));
		EXPECT_EQ(share(std::vector<Demand>{ demand(140, 0, 0), demand(100, 0, 0, 0) }, 16), (std::vector<uint32_t>{ 0, kSizes }));
	}

	TEST(ImpostorShare, NoMoreCellsThanThereAreNoneForNoCopy) {
		std::mt19937 random(309);
		for (int round = 0; round < 200; ++round) {
			std::vector<Demand> demands(1 + random() % 300);
			for (auto& d : demands) {
				for (auto& copies : d.copiesAt) {
					copies = random() % 3 == 0 ? 0u : random() % 2000;
				}
				for (auto& copies : d.sharpAt) {
					copies = random() % 3 == 0 ? 0u : random() % 2000;
				}
				d.made = random() % (kSizes + 1);
				d.weight = 1 + random() % 5000;
			}
			const uint64_t cells = 1 + random() % 1024;
			const auto shares = share(demands, cells);
			uint64_t taken = 0;
			for (size_t i = 0; i < demands.size(); ++i) {
				taken += cellsOf(shares[i]);
				if (shares[i] < kSizes) {
					EXPECT_GT(servedAt(demands[i], shares[i]), 0u);
				}
			}
			EXPECT_LE(taken, cells);
		}
	}
}
