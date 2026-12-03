#include <algorithm>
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

	TEST(LimbRule, OneTurnIsItsThreeTurnsInTurn) {
		// sfeLimbTurn's one quaternion turns a point as sfeLimbTurnAbout does three times: about the limb's own axis by
		// the twist, then about dir x across, then dir x along, each by its angle times its axis's length -- with the
		// limb leaning any way, lying along the wind or across it, in any wind's way and up to 80 degrees.
		uint32_t seed = 12345u;
		const auto next = [&seed](const float lo, const float hi) {
			seed = seed * 1664525u + 1013904223u;
			return lo + (hi - lo) * static_cast<float>(seed >> 8) / 16777216.f;
		};
		const auto unit = [](const vec3 v) { return v * (1.f / std::sqrt(dot(v, v))); };
		float worst = 0.f;
		for (int i = 0; i < 4000; ++i) {
			const float blows = next(0.f, 6.2831853f);
			const vec3 along{ std::cos(blows), 0.f, std::sin(blows) };
			const vec3 across{ along.z, 0.f, -along.x };
			vec3 dir = unit(vec3(next(-1.f, 1.f), next(-0.2f, 1.f), next(-1.f, 1.f)));
			if (i % 10 == 1) {
				dir = along;
			} else if (i % 10 == 2) {
				dir = across * -1.f;
			}
			const vec3 angles{ next(-1.4f, 1.4f), next(-1.4f, 1.4f), next(-1.f, 1.f) };
			const float share = next(0.f, 1.f);
			const vec3 v{ next(-3.f, 3.f), next(-3.f, 3.f), next(-3.f, 3.f) };
			vec3 three = sfeLimbTurnAbout(v, dir, angles.z * share);
			three = sfeLimbTurnAbout(three, cross(dir, across), angles.y * share);
			three = sfeLimbTurnAbout(three, cross(dir, along), angles.x * share);
			worst = std::max(worst, apart(sfeLimbTurn(v, dir, along, across, angles, share), three) / std::max(apart(v, vec3(0.f, 0.f, 0.f)), 1e-3f));
		}
		EXPECT_LT(worst, 2e-6f) << "as far apart as a float's rounding, of the point's distance from the pivot";
	}

	TEST(LimbRule, ALimbLeansAsSfeLimbBentSays) {
		// sfeLimbAngles takes sfeLimbBent's lean over the push as one power of the slope's square: a limb with no swing
		// leans as far as sfeLimbBent bends its slope (bend times its push) over bend, from a breath to lying down.
		for (const float bend : { 1.f, 2.5f, 6.f }) {
			for (float give = 1e-4f; give < 200.f; give *= 1.7f) {
				const float lean = sfeLimbAngles(give, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, bend).x;
				const float slope = give * bend;
				EXPECT_NEAR(lean, sfeLimbBent(slope) / bend, 2e-6f * std::max(1.f, lean)) << "give " << give << " bend " << bend;
			}
		}
		EXPECT_EQ(sfeLimbAngles(0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 1.f, 0.f, 0.f, 2.f).x, 0.f) << "no push, no lean";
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

	namespace {
		Limbs::Record limbOf(const float holder, const vec3 pivot, const vec3 axis, const float lean, const float hz,
			const float flutter = 0.f, const float flutterHz = 0.f, const float phase = 0.f, const float bend = 2.f) {
			Limbs::Record record;
			record.holder = holder;
			record.pivot[0] = pivot.x;
			record.pivot[1] = pivot.y;
			record.pivot[2] = pivot.z;
			record.axis[0] = axis.x;
			record.axis[1] = axis.y;
			record.axis[2] = axis.z;
			record.lean = lean;
			record.hz = hz;
			record.flutter = flutter;
			record.flutterHz = flutterHz;
			record.phase = phase;
			record.bend = bend;
			return record;
		}

		Vertex3D at(const uint32_t limb, const vec3 position) {
			Vertex3D vertex = naming(limb);
			vertex.position = position;
			return vertex;
		}

		// A point of `limb` (the file's records, holders as there) as sfe_wind.glsl's sfeWindLimbs moves it: the wind along
		// +x at `speed` over kSfeLimbWindRef, the gust as sfeWindGust has it at the origin, every number of record 0 at 1
		// but the swing.
		vec3 swayed(const std::vector<Limbs::Record>& records, size_t limb, vec3 p, const float speed, const float swing,
			const float seconds) {
			const float gust = 0.6f + 0.4f * std::sin(-seconds * 1.1f) * std::sin(-seconds * 0.43f + 1.3f);
			const vec3 rest = p;
			for (int depth = 0; depth < kSfeLimbDepth; ++depth) {
				const auto& one = records[limb];
				const vec3 pivot{ one.pivot[0], one.pivot[1], one.pivot[2] };
				const vec3 axis{ one.axis[0], one.axis[1], one.axis[2] };
				const float reach = dot(axis, axis);
				const float share = sfeLimbShare(dot(rest - pivot, axis) / reach, one.bend);
				const vec3 angles = sfeLimbAngles(one.lean, one.hz, one.flutter, one.flutterHz, one.phase, speed, gust, swing, seconds,
					one.bend);
				p = pivot + sfeLimbTurn(p - pivot, axis * (1.f / std::sqrt(reach)), kAlong, kAcross, angles, share);
				if (one.holder < 0.f) {
					break;
				}
				limb = static_cast<size_t>(one.holder);
			}
			return p;
		}
	}

	// How fast the limbs a limb hangs on turn its points at the most (Limbs::speedSums, sfeLimbHeldSpeedMost): its sums
	// over them, of the most any of its vertices takes of each one's turn times how far it can be from that one's pivot.
	TEST(Limbs, SumsEachLimbsHoldersByHowFarItsVerticesCanBe) {
		std::vector<Limbs::Record> records{ limbOf(-1.f, { 0.f, 0.f, 0.f }, { 0.f, 4.f, 0.f }, 0.2f, 0.5f),
			limbOf(0.f, { 0.f, 3.f, 0.f }, { 2.f, 0.f, 0.f }, 0.3f, 1.f, 0.4f, 3.f) };
		std::vector<Vertex3D> vertices{ at(0u, { 0.f, 4.f, 0.f }), at(1u, { 2.f, 3.f, 0.f }), at(1u, { 1.f, 3.f, 0.f }) };
		Limbs::speedSums(records, { &vertices });
		for (const float sum : records[0].sums) {
			EXPECT_EQ(sum, 0.f) << "the stem hangs on nothing: its own turns are its points' own (sfeLimbOwnSpeedMost)";
		}
		// The twig's tip 2 m from its pivot and that pivot 3 m up the stem: 5 m from the stem's foot at the most, at three
		// quarters of the stem's height, so of its turn (a bend of 2, u^1).
		EXPECT_FLOAT_EQ(records[1].sums[0], 0.75f * 5.f * 0.2f);
		EXPECT_FLOAT_EQ(records[1].sums[1], 0.75f * 5.f * 0.2f * 0.5f);
		EXPECT_FLOAT_EQ(records[1].sums[2], 0.f);
	}

	namespace {
		// Metres a second a point of `limb` goes at the most, as sfe_wind.glsl's sfeWindLimbsSpeed has it: every number of
		// record 0 at 1 but the swing, the model at its own size.
		float mostOf(const std::vector<Limbs::Record>& records, const size_t limb, const vec3 p, const float speed, const float swing) {
			const auto& own = records[limb];
			const vec3 pivot{ own.pivot[0], own.pivot[1], own.pivot[2] };
			const vec3 axis{ own.axis[0], own.axis[1], own.axis[2] };
			const float reach = dot(axis, axis);
			const vec3 fromPivot = p - pivot;
			const float share = sfeLimbShare(dot(fromPivot, axis) / reach, own.bend);
			const vec3 rates = sfeLimbTurnRates(own.lean, own.hz, own.flutter, own.flutterHz, speed, swing);
			return sfeLimbOwnSpeedMost(fromPivot, axis * (1.f / std::sqrt(reach)), share, rates)
				+ sfeLimbHeldSpeedMost(own.sums[0], own.sums[1], own.sums[2], 1.f, 1.f, 1.f, swing, speed, 1.f);
		}
	}

	// No point of a tree goes faster than its most says, in any wind, at any time; the fastest of a limb's within twelve
	// times of the most of its points (in a strong wind a limb bent over swings less, sfeLimbBent, which the most leaves
	// out). A stem, a bough on it and a sprig of leaves on that, swayed half a minute frame by frame.
	TEST(Limbs, NoPointGoesFasterThanItsMost) {
		std::vector<Limbs::Record> records{ limbOf(-1.f, { 0.f, 0.f, 0.f }, { 0.f, 4.f, 0.f }, 0.15f, 0.4f),
			limbOf(0.f, { 0.f, 3.f, 0.f }, { 1.5f, 0.5f, 0.3f }, 0.3f, 1.1f, 0.f, 0.f, 0.2f),
			limbOf(1.f, { 1.5f, 3.5f, 0.3f }, { 0.2f, 0.1f, -0.1f }, 0.4f, 2.f, 0.5f, 4.f, 0.7f, 1.5f) };
		std::vector<Vertex3D> vertices{ at(0u, { 0.f, 2.f, 0.f }), at(0u, { 0.f, 4.f, 0.f }), at(1u, { 0.8f, 3.3f, 0.15f }),
			at(1u, { 1.5f, 3.5f, 0.3f }), at(2u, { 1.6f, 3.6f, 0.35f }), at(2u, { 1.7f, 3.5f, 0.1f }), at(2u, { 1.75f, 3.7f, 0.25f }) };
		Limbs::speedSums(records, { &vertices });
		constexpr float kStep = 1.f / 240.f;
		for (const float speed : { 0.5f, 1.5f }) {
			for (const float swing : { 0.f, 0.35f, 1.f }) {
				std::vector<float> limbFastest(records.size(), 0.f);
				std::vector<float> limbMost(records.size(), 0.f);
				for (const auto& vertex : vertices) {
					const size_t limb = static_cast<size_t>(vertex.color.x * 256.f);
					const float most = mostOf(records, limb, vertex.position, speed, swing);
					float fastest = 0.f;
					vec3 was = swayed(records, limb, vertex.position, speed, swing, 0.f);
					for (int step = 1; step <= 240 * 30; ++step) {
						const vec3 now = swayed(records, limb, vertex.position, speed, swing, static_cast<float>(step) * kStep);
						fastest = (std::max)(fastest, apart(now, was) / kStep);
						was = now;
					}
					EXPECT_LE(fastest, most) << "limb " << limb << ", speed " << speed << ", swing " << swing;
					limbFastest[limb] = (std::max)(limbFastest[limb], fastest);
					limbMost[limb] = (std::max)(limbMost[limb], most);
				}
				for (size_t limb = 0; limb < records.size(); ++limb) {
					EXPECT_GT(limbFastest[limb], limbMost[limb] / 12.f) << "limb " << limb << ", speed " << speed << ", swing " << swing;
				}
			}
		}
	}
}
