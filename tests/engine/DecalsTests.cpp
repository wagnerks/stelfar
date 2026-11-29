#include <cmath>
#include <vector>

#include <gtest/gtest.h>
#include <json/json.h>

#include "mathModule/VectorOperations.h"
#include "renderModule/DecalGrid.h"
#include "renderModule/Decals.h"

// Decals as what they are held to: a point finds the decals that reach it and no others, each set on its own; a box
// maps what lies in it onto its picture the right way up; a file says what the fields say; a picture's levels keep the
// colour of its shape and not of what is round it.
namespace SFE::DecalsTests {
	using Render::Decal;
	using Render::DecalStreams;
	using Render::buildDecalStreams;
	using Render::decalsNear;

	Decal decal(const Math::Vec3 at, const float half = 0.1f) {
		Decal d;
		d.at = at;
		d.halfWidth = half;
		d.halfHeight = half;
		d.halfDepth = 0.05f;
		return d;
	}

	DecalStreams built(const std::vector<std::vector<Decal>>& sets) {
		std::vector<const std::vector<Decal>*> pointers;
		for (const auto& set : sets) {
			pointers.push_back(&set);
		}
		return buildDecalStreams(pointers);
	}

	// The box's coordinates of a point, as the shader works them out.
	Math::Vec3 inBox(const Render::GpuDecal& g, const Math::Vec3& p) {
		const auto row = [&](const float r[4]) { return r[0] * p.x + r[1] * p.y + r[2] * p.z + r[3]; };
		return { row(g.rows[0]), row(g.rows[1]), row(g.rows[2]) };
	}

	TEST(Decals, APointFindsWhatReachesIt) {
		const auto s = built({ { decal({ 0.f, 0.f, 0.f }), decal({ 5.f, 0.f, 0.f }) } });
		const auto here = decalsNear(s, 1, { 0.02f, 0.f, 0.02f });
		ASSERT_FALSE(here.empty());
		EXPECT_NE(std::find(here.begin(), here.end(), 0u), here.end());
		EXPECT_EQ(std::find(here.begin(), here.end(), 1u), here.end());
		EXPECT_TRUE(decalsNear(s, 1, { 2.5f, 0.f, 0.f }).empty());
	}

	TEST(Decals, OutsideEverythingIsNothing) {
		const auto s = built({ { decal({ 0.f, 0.f, 0.f }) } });
		EXPECT_TRUE(decalsNear(s, 1, { 50.f, 0.f, 0.f }).empty());
		EXPECT_TRUE(decalsNear(s, 1, { -50.f, 0.f, 0.f }).empty());
	}

	TEST(Decals, SetsAreApart) {
		const auto s = built({ { decal({ 0.f, 0.f, 0.f }) }, { decal({ 10.f, 0.f, 0.f }) } });
		EXPECT_TRUE(decalsNear(s, 1, { 10.f, 0.f, 0.f }).empty());
		EXPECT_TRUE(decalsNear(s, 2, { 0.f, 0.f, 0.f }).empty());
		const auto second = decalsNear(s, 2, { 10.f, 0.f, 0.f });
		ASSERT_EQ(second.size(), 1u);
		EXPECT_EQ(second[0], 1u); // its record comes after the first set's
	}

	TEST(Decals, NoSetIsNothing) {
		const auto s = built({ {}, { decal({ 0.f, 0.f, 0.f }) } });
		EXPECT_TRUE(decalsNear(s, 0, { 0.f, 0.f, 0.f }).empty());
		EXPECT_TRUE(decalsNear(s, 1, { 0.f, 0.f, 0.f }).empty()); // an empty set
		EXPECT_TRUE(decalsNear(s, 3, { 0.f, 0.f, 0.f }).empty()); // past the sets
		EXPECT_EQ(decalsNear(s, 2, { 0.f, 0.f, 0.f }).size(), 1u);
	}

	TEST(Decals, ALargeDecalIsFoundAllOverIt) {
		std::vector<Decal> set(5, decal({ 3.f, 0.f, 3.f }, 0.05f));
		set[0] = decal({ 3.f, 0.f, 0.f }, 0.05f);
		set.push_back(decal({ 0.f, 0.f, 0.f }, 2.f));
		const auto s = built({ set });
		for (const float x : { -1.8f, -0.9f, 0.f, 0.9f, 1.8f }) {
			for (const float z : { -1.8f, 0.f, 1.8f }) {
				const auto found = decalsNear(s, 1, { x, 0.f, z });
				EXPECT_NE(std::find(found.begin(), found.end(), 5u), found.end()) << x << " " << z;
			}
		}
	}

	TEST(Decals, ACrowdedCellKeepsTheLatestInOrder) {
		std::vector<Decal> set(Render::kMaxDecalsInCell + 10, decal({ 0.f, 0.f, 0.f }));
		const auto found = decalsNear(built({ set }), 1, { 0.f, 0.f, 0.f });
		ASSERT_EQ(found.size(), Render::kMaxDecalsInCell);
		EXPECT_EQ(found.back(), set.size() - 1);
		EXPECT_EQ(found.front(), set.size() - Render::kMaxDecalsInCell);
	}

	TEST(Decals, SpreadWideItStaysBounded) {
		const auto s = built({ { decal({ -1500.f, 0.f, -1500.f }), decal({ 1500.f, 40.f, 1500.f }) } });
		const uint32_t head = s.grid[1];
		EXPECT_LE(static_cast<uint64_t>(s.grid[head + 4]) * s.grid[head + 5] * s.grid[head + 6], Render::kMaxDecalCells);
		EXPECT_EQ(decalsNear(s, 1, { 1500.f, 40.f, 1500.f }).size(), 1u);
		EXPECT_EQ(decalsNear(s, 1, { -1500.f, 0.f, -1500.f }).size(), 1u);
	}

	TEST(Decals, TheBoxIsWhereItIsSaidToBe) {
		Decal d = decal({ 1.f, 2.f, 3.f });
		d.normal = { 1.f, 0.f, 0.f };
		d.up = { 0.f, 1.f, 0.f };
		d.halfWidth = 0.5f;
		d.halfHeight = 0.25f;
		d.halfDepth = 0.1f;
		const auto g = Render::gpuDecal(d);
		const auto middle = inBox(g, d.at);
		EXPECT_NEAR(middle.x, 0.f, 1e-5f);
		EXPECT_NEAR(middle.y, 0.f, 1e-5f);
		EXPECT_NEAR(middle.z, 0.f, 1e-5f);
		EXPECT_NEAR(inBox(g, { 1.f, 2.25f, 3.f }).y, 1.f, 1e-5f); // its top
		EXPECT_NEAR(inBox(g, { 1.1f, 2.f, 3.f }).z, 1.f, 1e-5f);  // off the surface
		// Looking against the normal, along -x with y up, the right hand is -z.
		EXPECT_NEAR(inBox(g, { 1.f, 2.f, 2.5f }).x, 1.f, 1e-5f);
	}

	TEST(Decals, UpIsSquaredAgainstTheNormal) {
		Decal d = decal({ 0.f, 0.f, 0.f });
		d.normal = { 0.f, 0.f, 1.f };
		d.up = { 0.f, 1.f, 1.f }; // leans along the normal
		d.halfHeight = 1.f;
		EXPECT_NEAR(inBox(Render::gpuDecal(d), { 0.f, 1.f, 0.f }).y, 1.f, 1e-5f);
	}

	TEST(Decals, UpAlongTheNormalStillMakesABox) {
		Decal d = decal({ 0.f, 0.f, 0.f });
		d.normal = { 0.f, 1.f, 0.f };
		d.up = { 0.f, 1.f, 0.f };
		const auto g = Render::gpuDecal(d);
		for (int r = 0; r < 3; ++r) {
			EXPECT_GT(std::abs(g.rows[r][0]) + std::abs(g.rows[r][1]) + std::abs(g.rows[r][2]), 0.f);
		}
	}

	TEST(Decals, AFileSaysWhatItSays) {
		Json::Value root;
		root["pictures"].append("decals/test_a.png");
		root["pictures"].append("decals/test_b.png");
		Json::Value e;
		e["p"] = 1;
		e["at"].append(1.f);
		e["at"].append(2.f);
		e["at"].append(3.f);
		e["size"].append(0.4f);
		e["size"].append(0.2f);
		e["depth"] = 0.06f;
		e["rough"] = 0.9f;
		e["relief"] = -0.5f;
		e["sharp"] = 1.f;
		e["cover"] = 0.8f;
		root["decals"].append(e);
		Json::Value bad;
		bad["p"] = 7;
		root["decals"].append(bad);
		auto& decals = Render::Decals::instance();
		const auto parsed = decals.parse(root);
		ASSERT_EQ(parsed.size(), 1u); // the one naming no picture is left out
		EXPECT_EQ(parsed[0].picture, decals.picture("decals/test_b.png"));
		EXPECT_FLOAT_EQ(parsed[0].at.y, 2.f);
		EXPECT_FLOAT_EQ(parsed[0].halfWidth, 0.2f);
		EXPECT_FLOAT_EQ(parsed[0].halfHeight, 0.1f);
		EXPECT_FLOAT_EQ(parsed[0].halfDepth, 0.03f);
		EXPECT_FLOAT_EQ(parsed[0].roughness, 0.9f);
		EXPECT_FLOAT_EQ(parsed[0].metallic, -1.f); // not said: the surface's stays
		EXPECT_FLOAT_EQ(parsed[0].relief, -0.5f);
		EXPECT_FLOAT_EQ(parsed[0].sharp, 1.f);
		EXPECT_FLOAT_EQ(parsed[0].cover, 0.8f);
		// And sent to the shaders beside `sharp` (SfeDecal::more).
		const auto g = Render::gpuDecal(parsed[0]);
		EXPECT_FLOAT_EQ(g.more[0], 1.f);
		EXPECT_FLOAT_EQ(g.more[1], 0.8f);
		Json::Value plain = root;
		plain["decals"][0].removeMember("cover");
		EXPECT_FLOAT_EQ(decals.parse(plain)[0].cover, 0.f); // not said: the surface's relief stays
	}

	TEST(Decals, ThePictureOfAPathIsOneLayer) {
		auto& decals = Render::Decals::instance();
		EXPECT_EQ(decals.picture("decals/same.png"), decals.picture("decals/same.png"));
		EXPECT_NE(decals.picture("decals/same.png"), decals.picture("decals/other.png"));
	}

	TEST(Decals, TheWorldTakesAndLetsGo) {
		auto& decals = Render::Decals::instance();
		decals.clearWorld();
		Json::Value args;
		args["picture"] = "decals/same.png";
		EXPECT_NE(decals.command(args).find("1"), std::string::npos);
		EXPECT_EQ(decals.worldCount(), 1u);
		args = Json::Value();
		args["clear"] = true;
		decals.command(args);
		EXPECT_EQ(decals.worldCount(), 0u);
	}

	TEST(Decals, ALevelKeepsTheColourOfTheShape) {
		// Two texels of red, fully there, beside two of green that are not there at all.
		const std::vector<uint8_t> picture = { 255, 0, 0, 255, 0, 255, 0, 0, 255, 0, 0, 255, 0, 255, 0, 0 };
		const auto level = Render::nextDecalLevel(picture.data(), 2);
		ASSERT_EQ(level.size(), 4u);
		EXPECT_EQ(level[0], 255);
		EXPECT_EQ(level[1], 0);
		EXPECT_NEAR(level[3], 128, 1);
	}

	TEST(Decals, FittingKeepsTheShapeAndItsColour) {
		std::vector<uint8_t> picture(4u * 4u * 4u, 0u);
		for (int i = 0; i < 16; ++i) { // the left half blue and there, the right white and not
			const bool left = (i % 4) < 2;
			picture[i * 4 + 0] = left ? 0 : 255;
			picture[i * 4 + 1] = left ? 0 : 255;
			picture[i * 4 + 2] = 255;
			picture[i * 4 + 3] = left ? 255 : 0;
		}
		const auto fitted = Render::fitDecalPicture(picture.data(), 4, 4, 2);
		ASSERT_EQ(fitted.size(), 16u);
		EXPECT_EQ(fitted[0], 0);
		EXPECT_EQ(fitted[3], 255);
		EXPECT_EQ(fitted[7], 0); // the right half not there
	}
}
