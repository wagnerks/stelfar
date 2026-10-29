#include <cmath>
#include <functional>
#include <string>

#include <gtest/gtest.h>

#include "core/FileSystem.h"
#include "renderModule/SkyCoverRule.h"
#include "renderModule/renderPasses/SkyCoverPass.h"

// What stands over a point and how much of the sky's light it leaves it (shaders/sfe_sky_cover.glsl, the lighting's rule,
// through SkyCoverRule.h): held to what a sky does -- all of it under the open sky, none under a roof, a clearing as much
// as the sky it shows, a wood that lets a share of the sky through as much as that share, a trunk's side as much as the
// side of the sky it faces -- and to the map it reads (SkyCoverPass::mapMatrix).
namespace SFE::SkyCoverTests {
	using Render::SkyCoverRule::sfeSkyCoverOpen;

	constexpr float kLift = 3.f;
	// What a ring of the rule's rays weighs on a level surface: the nearest the rule can come to a sky's share.
	constexpr float kRing = 1.f / 3.f;

	// The rule reading a world whose tops are `top(x, z)`, and whose gaps let `through` of the sky past them.
	struct World {
		World(std::function<float(float, float)> top, float through = 0.f) {
			Render::SkyCoverRule::mapOpen = [top = std::move(top), through](float x, float y, float z) {
				return y >= top(x, z) ? 1.f : through;
			};
		}
		~World() { Render::SkyCoverRule::mapOpen = {}; }
		World(const World&) = delete;
		World& operator=(const World&) = delete;
	};

	float level(float x, float y, float z) {
		return sfeSkyCoverOpen(x, y, z, 0.f, 1.f, 0.f, kLift);
	}

	// The share of an even sky's light a level surface takes through a round hole in a cover `high` over it, `wide` across.
	float through(const float wide, const float high) {
		const float r = wide * 0.5f;
		return r * r / (r * r + high * high);
	}

	TEST(SkyCover, AllOfTheSkyOverOpenGround) {
		const World world([](float, float) { return 0.f; });
		EXPECT_FLOAT_EQ(level(0.f, 0.f, 0.f), 1.f);
		EXPECT_FLOAT_EQ(sfeSkyCoverOpen(0.f, 0.f, 0.f, 1.f, 0.f, 0.f, kLift), 1.f) << "a wall's side under the open sky";
		EXPECT_FLOAT_EQ(sfeSkyCoverOpen(0.f, 5.f, 0.f, 0.f, -1.f, 0.f, kLift), 1.f) << "a leaf's underside under the open sky";
	}

	TEST(SkyCover, NoneUnderARoof) {
		const World world([](float, float) { return 10.f; });
		EXPECT_FLOAT_EQ(level(0.f, 0.f, 0.f), 0.f);
		EXPECT_FLOAT_EQ(sfeSkyCoverOpen(0.f, 0.f, 0.f, 0.f, -1.f, 0.f, kLift), 0.f);
		EXPECT_FLOAT_EQ(level(0.f, 10.f, 0.f), 1.f) << "on the roof itself";
	}

	// Grass, a body, a car's roof, a tent under its own shelter: lower than the lift over the point, they take none of it.
	TEST(SkyCover, WhatIsLowerThanTheLiftTakesNone) {
		const World world([](float, float) { return 0.9f * kLift; });
		EXPECT_FLOAT_EQ(level(0.f, 0.f, 0.f), 1.f);
	}

	// In the middle of a round clearing in a wood of even height, as much as the sky the clearing shows, to the share of one
	// of the rule's rings; wider, more of it; the wood taller, less.
	TEST(SkyCover, AClearingAsOpenAsTheSkyItShows) {
		const auto clearing = [](const float wide, const float high) {
			const World world([=](float x, float z) { return std::hypot(x, z) <= wide * 0.5f ? 0.f : high; });
			return level(0.f, 0.f, 0.f);
		};
		for (const auto [wide, high] : { std::pair{ 20.f, 20.f }, std::pair{ 60.f, 20.f }, std::pair{ 40.f, 15.f }, std::pair{ 40.f, 25.f },
			std::pair{ 12.f, 25.f } }) {
			EXPECT_NEAR(clearing(wide, high), through(wide, high), kRing * 0.5f + 1e-4f) << wide << " m across in a wood " << high << " m high";
		}
		EXPECT_GT(clearing(60.f, 20.f), clearing(20.f, 20.f));
		EXPECT_LT(clearing(40.f, 25.f), clearing(40.f, 10.f));
	}

	// A wood whose crowns let a share of the sky through their gaps: the floor and the trunks under it take that share, and
	// so does a leaf inside a crown with more of it over it.
	TEST(SkyCover, AWoodAsOpenAsItsGaps) {
		for (const float gaps : { 0.f, 0.25f, 0.6f }) {
			const World world([](float, float) { return 20.f; }, gaps);
			EXPECT_NEAR(level(0.f, 0.f, 0.f), gaps, 1e-5f);
			EXPECT_NEAR(sfeSkyCoverOpen(0.f, 12.f, 0.f, 0.3f, 0.9f, 0.f, kLift), gaps, 1e-5f) << "a leaf 8 m under the crown's top";
			EXPECT_FLOAT_EQ(level(0.f, 18.f, 0.f), 1.f) << "a leaf in the crown's top, less than a lift under it";
		}
	}

	// At a wood's edge, a level surface takes half the sky; a trunk's side towards the open nearly all of its share, its side
	// towards the wood nearly none.
	TEST(SkyCover, ATrunksSideAsOpenAsTheSkyItFaces) {
		const World world([](float x, float) { return x > 0.f ? 20.f : 0.f; });
		EXPECT_NEAR(level(0.f, 1.f, 0.f), 0.5f, 1e-5f);
		EXPECT_GT(sfeSkyCoverOpen(0.f, 1.f, 0.f, -1.f, 0.f, 0.f, kLift), 0.9f);
		EXPECT_LT(sfeSkyCoverOpen(0.f, 1.f, 0.f, 1.f, 0.f, 0.f, kLift), 0.1f);
	}

	// The map's matrix as the lighting reads it (deferred_shading.fs's skyCoverTap: xy * 0.5 + 0.5 across, z * 0.5 + 0.5
	// deep): its square round the centre, the higher of two points the nearer, so a lookup compared LessEqual is 1 for a
	// point at or over the top there.
	TEST(SkyCover, TheMapLooksStraightDown) {
		const Math::Vec3 centre{ 40.f, 10.f, -24.f };
		const auto m = Render::RenderPasses::SkyCoverPass::mapMatrix(centre, 64.f);
		const auto at = [&](float x, float y, float z) { return m * Math::Vec4{ x, y, z, 1.f }; };
		EXPECT_NEAR(at(40.f, 0.f, -24.f).x, 0.f, 1e-5f);
		EXPECT_NEAR(at(40.f, 0.f, -24.f).y, 0.f, 1e-5f);
		EXPECT_NEAR(at(104.f, 0.f, -24.f).x, 1.f, 1e-5f);
		EXPECT_NEAR(at(-24.f, 0.f, -24.f).x, -1.f, 1e-5f);
		EXPECT_NEAR(at(40.f, 0.f, 40.f).y, 1.f, 1e-5f);
		EXPECT_NEAR(at(40.f, 0.f, -88.f).y, -1.f, 1e-5f);
		EXPECT_NEAR(at(0.f, 160.f, 0.f).z, -1.f, 1e-5f) << "150 m over the centre, its top";
		EXPECT_NEAR(at(0.f, -240.f, 0.f).z, 1.f, 1e-5f) << "250 m under it, its bottom";
		EXPECT_LT(at(3.f, 20.f, 5.f).z, at(3.f, 19.f, 5.f).z);
		EXPECT_FLOAT_EQ(at(3.f, 20.f, 5.f).w, 1.f);
	}

	// The lighting and the eye's exposure take the rule, through the one reading of the map, instead of a copy of their own.
	TEST(SkyCover, TheLightingAndTheEyeTakeTheRule) {
		std::string map;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_sky_cover_map.glsl", map));
		EXPECT_NE(map.find("#include \"sfe_sky_cover.glsl\""), std::string::npos);
		for (const char* path : { "shaders/deferred_shading.fs", "shaders/sky_cover_eye.fs" }) {
			std::string shader;
			ASSERT_TRUE(FileSystem::readFile(path, shader)) << path;
			EXPECT_NE(shader.find("#include \"sfe_sky_cover_map.glsl\""), std::string::npos) << path;
			EXPECT_NE(shader.find("sfeSkyCoverOpen("), std::string::npos) << path;
		}
	}
}
