#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

#include "EngineTestFixture.h"
#include "renderModule/LimbRule.h"
#include "renderModule/Limbs.h"

namespace SFE::EngineTests {
	using Render::Limbs;
	using namespace Render::LimbRule;

	namespace {
		const vec3 kAlong{ 1.f, 0.f, 0.f }; // the wind blows along +x
		const vec3 kAcross{ 0.f, 0.f, -1.f };

		// A limb standing straight up `height` from the origin, as the shader turns a point of it (sfe_wind.glsl).
		struct Upright {
			float height = 2.f;
			float give = 0.2f;
			float hz = 1.f;
			float flutter = 0.f;
			float flutterHz = 3.f;
			float phase = 0.f;
			float bend = 2.f;

			vec3 moved(const vec3 point, const float speed, const float gust, const float swing, const float seconds) const {
				const vec3 axis{ 0.f, height, 0.f };
				const vec3 angles = sfeLimbAngles(give, hz, flutter, flutterHz, phase, speed, gust, swing, seconds, bend);
				const float share = sfeLimbShare(dot(point, axis) / dot(axis, axis), bend);
				return sfeLimbTurn(point, vec3(0.f, 1.f, 0.f), kAlong, kAcross, angles, share);
			}
		};

		float apart(const vec3 a, const vec3 b) {
			const vec3 d = a - b;
			return std::sqrt(dot(d, d));
		}

		std::vector<unsigned char> fileOf(const std::vector<Limbs::Record>& records, const char* magic = Limbs::kMagic) {
			std::vector<unsigned char> bytes(8 + sizeof(uint32_t) + records.size() * sizeof(Limbs::Record));
			std::memcpy(bytes.data(), magic, 8);
			const auto count = static_cast<uint32_t>(records.size());
			std::memcpy(bytes.data() + 8, &count, sizeof(count));
			if (!records.empty()) {
				std::memcpy(bytes.data() + 12, records.data(), records.size() * sizeof(Limbs::Record));
			}
			return bytes;
		}

		Limbs::Record heldBy(const float holder) {
			Limbs::Record record;
			record.holder = holder;
			return record;
		}

		// A vertex naming a limb as the tree converter writes it: two base-256 digits, each in the middle of its step.
		Vertex3D naming(const uint32_t limb) {
			Vertex3D vertex;
			vertex.color = { (static_cast<float>(limb % 256u) + 0.5f) / 256.f, (static_cast<float>(limb / 256u) + 0.5f) / 256.f, 0.f, 1.f };
			return vertex;
		}
	}

	// How one limb moves in the wind (shaders/sfe_limbs.glsl through LimbRule.h): about its pivot, with the wind, as the
	// square of its speed; a sprig turning about its own stalk too; each at a beat of its own.
	TEST(LimbRule, StillAirMovesNothing) {
		const Upright limb;
		const vec3 tip{ 0.f, 2.f, 0.f };
		EXPECT_LT(apart(limb.moved(tip, 0.f, 1.f, 0.35f, 3.f), tip), 1e-6f);
	}

	TEST(LimbRule, ThePivotStaysAndTheTipGoesWithTheWind) {
		const Upright limb;
		const vec3 tip = limb.moved(vec3(0.f, 2.f, 0.f), 1.f, 1.f, 0.f, 0.f);
		const vec3 middle = limb.moved(vec3(0.f, 1.f, 0.f), 1.f, 1.f, 0.f, 0.f);
		EXPECT_LT(apart(limb.moved(vec3(0.f, 0.f, 0.f), 1.f, 1.f, 0.f, 0.f), vec3(0.f, 0.f, 0.f)), 1e-6f) << "its pivot stays";
		EXPECT_GT(tip.x, 0.3f) << "its tip goes with the wind, about its lean of 0.2 rad at 2 m";
		EXPECT_LT(std::abs(tip.z), 1e-4f) << "and not across it, with no swing";
		EXPECT_NEAR(apart(tip, vec3(0.f, 0.f, 0.f)), 2.f, 1e-4f) << "turned, not stretched";
		EXPECT_GT(middle.x, 0.f);
		EXPECT_LT(middle.x, 0.5f * tip.x) << "a beam bends most towards its tip";
	}

	TEST(LimbRule, ItBendsWhereItsBeamSags) {
		// A point goes aside as the limb's beam sags there, u^bend of its tip: a tapering trunk (bend 4) hardly at its
		// middle, a rod turned about its foot (bend 1) half.
		Upright trunk;
		trunk.give = 0.01f;
		trunk.bend = 4.f;
		const float tip = trunk.moved(vec3(0.f, 2.f, 0.f), 1.f, 1.f, 0.f, 0.f).x;
		EXPECT_NEAR(trunk.moved(vec3(0.f, 1.f, 0.f), 1.f, 1.f, 0.f, 0.f).x / tip, 0.0625f, 0.005f);
		EXPECT_NEAR(trunk.moved(vec3(0.f, 1.5f, 0.f), 1.f, 1.f, 0.f, 0.f).x / tip, 0.316f, 0.01f);
		Upright rod = trunk;
		rod.bend = 1.f;
		EXPECT_NEAR(rod.moved(vec3(0.f, 1.f, 0.f), 1.f, 1.f, 0.f, 0.f).x / rod.moved(vec3(0.f, 2.f, 0.f), 1.f, 1.f, 0.f, 0.f).x, 0.5f, 0.005f);
	}

	TEST(LimbRule, AWhipLaysItsTopDownBeforeItLeansWhole) {
		// Under one push, a limb bent near all in its top (bend 5) leans less from its pivot than one bending from its
		// foot: what faces the wind less is its top's slope, bend times its lean, and that never passes flat.
		const float whip = sfeLimbAngles(1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 5.f).x;
		const float beam = sfeLimbAngles(1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.7f).x;
		EXPECT_LT(whip, beam);
		EXPECT_LT(5.f * whip, 1.5708f);
		EXPECT_LT(5.f * sfeLimbAngles(100.f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 5.f).x, 1.5708f);
	}

	TEST(LimbRule, LeansAsTheSquareOfTheWind) {
		EXPECT_NEAR(sfeLimbAngles(0.02f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f).x / sfeLimbAngles(0.02f, 1.f, 0.f, 0.f, 0.f, 0.5f, 1.f, 0.f, 0.f, 1.f).x,
			4.f, 0.05f) << "bent a little, as the drag: the square of the speed";
		EXPECT_GT(sfeLimbAngles(0.4f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f).x, sfeLimbAngles(0.2f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f).x)
			<< "a limb given more lean (lighter, thinner, longer) leans further";
	}

	TEST(LimbRule, SwingsAboutItsLeanNeverAgainstTheWind) {
		float least = 1.f, most = 0.f;
		for (int step = 0; step <= 4000; ++step) {
			const float lean = sfeLimbAngles(2.f, 0.4f, 0.f, 0.f, 0.3f, 1.f, 0.2f, 0.9f, static_cast<float>(step) * 0.005f, 1.f).x;
			least = (std::min)(least, lean);
			most = (std::max)(most, lean);
		}
		EXPECT_GT(least, 0.f) << "in a lull, swinging far, it still leans with the wind";
		EXPECT_GT(most - least, 0.2f) << "and swings";
	}

	TEST(LimbRule, ABentLimbLeansLessThanItsPush) {
		// lean = push cos^2(lean), its closed form within 5%: a far push lays a limb down, never past flat.
		for (const float push : { 0.05f, 0.2f, 0.5f, 1.f, 2.f, 4.f, 10.f }) {
			double exact = push / (1.0 + push); // its root, by Newton's steps
			for (int step = 0; step < 50; ++step) {
				exact -= (exact - push * std::cos(exact) * std::cos(exact)) / (1.0 + push * std::sin(2.0 * exact));
			}
			const float lean = sfeLimbBent(push);
			EXPECT_NEAR(lean, exact, 0.055 * exact) << "a push of " << push;
			EXPECT_LE(lean, push);
		}
		EXPECT_LT(sfeLimbBent(1000.f), 1.5708f);
		EXPECT_LT(sfeLimbBent(1.f), sfeLimbBent(2.f)) << "a stronger push still leans it further";
	}

	TEST(LimbRule, EachSwingsAtItsOwnBeat) {
		// Its lean crosses its mean twice a beat: a light shoot's beat of 3 Hz six times a second, a trunk's of 0.4 Hz
		// not once in a second.
		const auto crossings = [](const float hz) {
			const float still = sfeLimbAngles(0.2f, hz, 0.f, 0.f, 0.1f, 1.f, 1.f, 0.f, 0.f, 1.f).x; // its lean with no swing
			int count = 0;
			float before = sfeLimbAngles(0.2f, hz, 0.f, 0.f, 0.1f, 1.f, 1.f, 0.35f, 0.f, 1.f).x - still;
			for (int step = 1; step <= 1000; ++step) {
				const float now = sfeLimbAngles(0.2f, hz, 0.f, 0.f, 0.1f, 1.f, 1.f, 0.35f, static_cast<float>(step) * 0.001f, 1.f).x - still;
				count += (now > 0.f) != (before > 0.f) ? 1 : 0;
				before = now;
			}
			return count;
		};
		EXPECT_EQ(crossings(3.f), 6);
		EXPECT_LE(crossings(0.4f), 1);
		EXPECT_NE(sfeLimbAngles(0.2f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.35f, 0.3f, 1.f).x, sfeLimbAngles(0.2f, 1.f, 0.f, 0.f, 0.5f, 1.f, 1.f, 0.35f, 0.3f, 1.f).x)
			<< "two limbs of other phases are out of step";
	}

	TEST(LimbRule, ASprigTurnsAboutItsStalkOnItsOwn) {
		Upright sprig;
		sprig.give = 0.f;
		sprig.flutter = 0.4f;
		const vec3 side{ 0.1f, 1.f, 0.f };
		const vec3 onItsStalk{ 0.f, 1.f, 0.f };
		const vec3 turned = sprig.moved(side, 1.f, 1.f, 0.f, 0.07f);
		EXPECT_GT(apart(turned, side), 1e-3f) << "its blade turns";
		EXPECT_NEAR(turned.y, side.y, 1e-5f) << "about its stalk, which stands up";
		EXPECT_LT(apart(sprig.moved(onItsStalk, 1.f, 1.f, 0.f, 0.07f), onItsStalk), 1e-6f) << "its stalk stays";
		Upright other = sprig;
		other.phase = 0.37f;
		EXPECT_GT(apart(other.moved(side, 1.f, 1.f, 0.f, 0.07f), turned), 1e-3f) << "another sprig flutters on its own";
		EXPECT_GT(apart(sprig.moved(side, 0.3f, 1.f, 0.f, 0.07f), side), 0.f) << "in a light wind too";
	}

	TEST(LimbRule, ALimbLyingAlongTheWindDoesNotBend) {
		const vec3 angles = sfeLimbAngles(0.3f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 1.f);
		const vec3 tip{ 1.f, 0.f, 0.f };
		EXPECT_LT(apart(sfeLimbTurn(tip, vec3(1.f, 0.f, 0.f), kAlong, kAcross, angles, 1.f), tip), 1e-6f);
	}

	TEST(LimbRule, ALimbIsCarriedByWhatItHangsOn) {
		// A twig sticking out across the wind from the top of a stem: still itself, it goes where the stem's lean takes
		// its pivot, as the shader turns it about its own pivot and then about the stem's.
		const Upright stem;
		const vec3 pivot{ 0.f, 2.f, 0.f };
		const vec3 tip{ 0.f, 2.f, 1.f };
		const vec3 still = vec3(0.f, 0.f, 0.f);
		const vec3 own = pivot + sfeLimbTurn(tip - pivot, vec3(0.f, 0.f, 1.f), kAlong, kAcross, still, 1.f);
		const vec3 carried = stem.moved(own, 1.f, 1.f, 0.f, 0.f);
		const vec3 pivotMoved = stem.moved(pivot, 1.f, 1.f, 0.f, 0.f);
		EXPECT_GT(carried.x, 0.3f) << "it goes with the stem";
		EXPECT_NEAR(apart(carried, pivotMoved), 1.f, 1e-4f) << "and stays on it";
	}

	// A model's limbs file (Limbs.h): read whole or not at all, each holder put at its place in the store, and each
	// vertex that names a limb pointed at that place.
	TEST(Limbs, ReadsAFileAndPlacesItsHolders) {
		std::vector<Limbs::Record> records;
		ASSERT_TRUE(Limbs::read(fileOf({ heldBy(-1.f), heldBy(0.f), heldBy(1.f) }), records));
		ASSERT_EQ(records.size(), 3u);
		Limbs::place(records, 10u);
		EXPECT_EQ(records[0].holder, 0.f) << "none is 0, the numbers' place, where a walk stops";
		EXPECT_EQ(records[1].holder, 10.f);
		EXPECT_EQ(records[2].holder, 11.f);
		std::vector<Limbs::Record> stray{ heldBy(5.f) };
		Limbs::place(stray, 10u);
		EXPECT_EQ(stray[0].holder, 0.f) << "a holder past the file's own is none: a walk never leaves the model";
	}

	TEST(Limbs, RefusesWhatIsNotOne) {
		std::vector<Limbs::Record> records;
		EXPECT_FALSE(Limbs::read(fileOf({ heldBy(-1.f) }, "SFELIMB0"), records));
		auto cut = fileOf({ heldBy(-1.f), heldBy(0.f) });
		cut.pop_back();
		EXPECT_FALSE(Limbs::read(cut, records)) << "short of its count";
		EXPECT_FALSE(Limbs::read({}, records));
		EXPECT_TRUE(Limbs::read(fileOf({}), records)) << "none is a file";
	}

	TEST(Limbs, PointsEachVertexAtItsLimb) {
		std::vector<Vertex3D> vertices{ naming(0u), naming(261u), naming(400u), Vertex3D{} };
		vertices[3].color = { 1.f, 1.f, 1.f, 0.5f };
		Limbs::point(vertices, 1000u, 300u);
		EXPECT_EQ(vertices[0].color.x, 1000.f);
		EXPECT_EQ(vertices[0].color.w, Limbs::kMarker);
		EXPECT_EQ(vertices[1].color.x, 1261.f) << "its two digits, 5 and 1";
		EXPECT_EQ(vertices[2].color.w, 1.f) << "one past the model's limbs is left";
		EXPECT_EQ(vertices[3].color.w, 0.5f) << "a colour naming none is left";
	}
}
