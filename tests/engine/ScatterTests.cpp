#include <array>
#include <cmath>
#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "renderModule/Scatter.h"
#include "renderModule/ScatterRules.h"

// The scatter's rules (ScatterRules) and its registry (Scatter): how far a thing is drawn and how fewer of them stand for
// the rest further off; which things a chunk of a band is worth placing, and that its slot holds them; the far ones'
// lattices on the line of the ground against the sky; a card model's coarser levels; layers declared, refused, tuned.
namespace SFE::ScatterTests {
	using namespace Render::ScatterRules;
	namespace Scatter = Render::Scatter;

	constexpr int kLattices = 4;
	// The pixels a metre a metre away on a screen 1080 lines high under the default camera's 45 degrees.
	constexpr float kPixelsPerMetre = 540.f / 0.41421356f;

	// A coarser lattice's cell is a finest cell under it, and that cell stands in it: its rank reaches the lattice.
	TEST(ScatterRules, ACoarserCellIsAFinerOneUnderIt) {
		for (int level = 0; level < kLattices; ++level) {
			for (int cz = -40; cz < 40; ++cz) {
				for (int cx = -40; cx < 40; ++cx) {
					const auto [x, z] = representative(level, cx, cz);
					EXPECT_EQ(x >> level, cx);
					EXPECT_EQ(z >> level, cz);
					EXPECT_GE(rank(x, z, kLattices), level);
				}
			}
		}
	}

	// Nested: the cell a lattice keeps is one the next finer lattice keeps too, so as the eye goes back from it nothing
	// moves -- the finer cells round it only shrink away.
	TEST(ScatterRules, EachLatticesCellsAreSomeOfTheFinerOnes) {
		for (int level = 1; level < kLattices; ++level) {
			for (int cz = -30; cz < 30; ++cz) {
				for (int cx = -30; cx < 30; ++cx) {
					const auto coarse = representative(level, cx, cz);
					const auto finer = representative(level - 1, coarse[0] >> (level - 1), coarse[1] >> (level - 1));
					EXPECT_EQ(coarse, finer);
				}
			}
		}
	}

	// One finest cell in four stands in the next lattice, one in sixteen in the one after: the coarser the fewer, as the
	// spacing doubles.
	TEST(ScatterRules, EachLatticeKeepsAQuarterOfTheOneBefore) {
		int counts[kLattices]{};
		for (int z = -200; z < 200; ++z) {
			for (int x = -200; x < 200; ++x) {
				++counts[rank(x, z, kLattices)];
			}
		}
		const double all = 400.0 * 400.0;
		double atLeast = all;
		for (int r = 0; r < kLattices - 1; ++r) {
			atLeast -= counts[r];
			EXPECT_NEAR(atLeast / all, std::pow(0.25, r + 1), 0.01) << "rank " << r + 1 << " and up";
		}
	}

	// A cell is whole until three quarters of the way to the next lattice and gone at it; one standing in the coarser
	// lattice stays whole; nothing jumps on the way.
	TEST(ScatterRules, ACellShrinksAwayAsTheNextLatticeTakesOver) {
		EXPECT_FLOAT_EQ(lasts(0, 0.5f, kLattices), 1.f);
		EXPECT_FLOAT_EQ(lasts(0, 0.75f, kLattices), 1.f);
		EXPECT_FLOAT_EQ(lasts(0, 1.f, kLattices), 0.f);
		EXPECT_FLOAT_EQ(lasts(1, 1.f, kLattices), 1.f);
		EXPECT_FLOAT_EQ(lasts(kLattices - 1, 3.99f, kLattices), 1.f);
		for (int r = 0; r < kLattices; ++r) {
			float before = lasts(r, 0.f, kLattices);
			for (float at = 0.f; at < kLattices; at += 0.001f) {
				const float now = lasts(r, at, kLattices);
				EXPECT_LE(std::fabs(now - before), 0.01f) << "rank " << r << " at " << at;
				before = now;
			}
		}
	}

	// The lattice drawn grows with the distance: the finest where the near ones shrink away, one coarser each doubling.
	TEST(ScatterRules, TheLatticeDoublesWithTheDistance) {
		EXPECT_FLOAT_EQ(level(30.f, 66.f, kLattices), 0.f);
		EXPECT_FLOAT_EQ(level(66.f, 66.f, kLattices), 0.f);
		EXPECT_NEAR(level(132.f, 66.f, kLattices), 1.f, 1e-5f);
		EXPECT_NEAR(level(264.f, 66.f, kLattices), 2.f, 1e-5f);
		EXPECT_LT(level(5000.f, 66.f, kLattices), static_cast<float>(kLattices));
	}

	// Out to `full` every thing is whole; past it a thing's scale goes down smoothly to nothing before it is dropped, as
	// the eye goes back from it, rather than whole one step and gone the next.
	TEST(ScatterRules, AThinnedThingShrinksAwayBeforeItIsDropped) {
		constexpr float kFull = 30.f;
		for (int n = 0; n < 200; ++n) {
			const float lot = (static_cast<float>(n) + 0.5f) / 200.f;
			float before = thinned(lot, 29.f * 29.f, kFull, 2.f);
			EXPECT_FLOAT_EQ(before, 1.f);
			for (float d = 29.f; d < 200.f; d += 0.05f) {
				const float now = thinned(lot, d * d, kFull, 2.f);
				EXPECT_LE(std::fabs(now - before), 0.05f) << "lot " << lot << " at " << d << " m";
				before = now;
			}
		}
	}

	// The share of them drawn whole is the share of the ground each stands for, as before they shrank away: (full / d)^2.
	TEST(ScatterRules, TheShareDrawnWholeIsTheThinningsShare) {
		constexpr float kFull = 30.f;
		for (const float d : { 40.f, 60.f, 85.f }) {
			int whole = 0;
			constexpr int kLots = 20000;
			const float grown = (std::min)(d / kFull, 2.f);
			for (int n = 0; n < kLots; ++n) {
				if (thinned((static_cast<float>(n) + 0.5f) / kLots, d * d, kFull, 2.f) >= grown * 0.999f) {
					++whole;
				}
			}
			EXPECT_NEAR(static_cast<double>(whole) / kLots, kFull * kFull / (d * d), 0.01) << d << " m";
		}
	}

	// A thing stands out to as far as it is tall over the reach's pixels: grass 0.6 metres tall under the default camera
	// drawn to 90 metres, whole to 30; twice as tall, twice as far; a narrower view (more pixels a metre) further.
	TEST(ScatterRules, AThingsReachIsItsSizeOnTheScreen) {
		EXPECT_NEAR(metresAt(0.6f, kPixelsPerMetre, 8.7f), 90.f, 0.5f);
		EXPECT_NEAR(metresAt(0.6f, kPixelsPerMetre, 26.f), 30.f, 0.5f);
		EXPECT_FLOAT_EQ(metresAt(1.2f, kPixelsPerMetre, 8.7f), 2.f * metresAt(0.6f, kPixelsPerMetre, 8.7f));
		EXPECT_GT(metresAt(0.6f, 2.f * kPixelsPerMetre, 8.7f), metresAt(0.6f, kPixelsPerMetre, 8.7f));
	}

	// A layer's things are whole out to where its least kind falls under the thinning's pixels; a layer that tiles the
	// ground (Scatter::Layer::tiles) out to all of its reach, however small its things are, so all of what it draws is in
	// the first band, whose slots hold every cell's thing (bandRoom 1): none of its cells is left out.
	TEST(ScatterRules, ALayerThatTilesIsWholeToItsReach) {
		constexpr float kReach = 29.f;
		EXPECT_NEAR(wholeTo(0.6f, 90.f, false, kPixelsPerMetre, 26.f), 30.f, 0.5f);
		EXPECT_FLOAT_EQ(wholeTo(0.6f, 90.f, false, kPixelsPerMetre, 26.f), metresAt(0.6f, kPixelsPerMetre, 26.f));
		EXPECT_FLOAT_EQ(wholeTo(0.05f, kReach, true, kPixelsPerMetre, 26.f), kReach);
		EXPECT_FLOAT_EQ(wholeTo(5.f, kReach, true, kPixelsPerMetre, 26.f), kReach);
		const float full = wholeTo(0.05f, kReach, true, kPixelsPerMetre, 26.f);
		for (float d = 0.f; d <= kReach; d += 0.5f) {
			EXPECT_EQ(band(d, full), 0) << d;
			EXPECT_FLOAT_EQ(thinned(0.999f, d * d, full, 1.f), 1.f) << d;
		}
		EXPECT_FLOAT_EQ(bandRoom(band(kReach, full)), 1.f);
	}

	// A chunk's band: the first out to twice the distance things start to thin, one more each doubling after; a band
	// starts where its chunks are no nearer.
	TEST(ScatterRules, BandsDoubleFromWhereThingsThin) {
		constexpr float kFull = 30.f;
		EXPECT_EQ(band(0.f, kFull), 0);
		EXPECT_EQ(band(59.f, kFull), 0);
		EXPECT_EQ(band(60.f, kFull), 1);
		EXPECT_EQ(band(121.f, kFull), 2);
		EXPECT_EQ(band(500.f, 0.f), 0);
		for (float d = 0.f; d < 2000.f; d += 3.7f) {
			const int b = band(d, kFull);
			EXPECT_LE(bandFrom(b, kFull), d + 1e-3f) << d;
			EXPECT_GT(bandFrom(b + 1, kFull), d) << d;
		}
	}

	// Nothing the thinning keeps anywhere in a chunk of a band is left out of its placing: every lot a thing is drawn by
	// at a distance at or past the band's start is worth placing there. And a kind whose reach ends before the band has
	// nothing in it.
	TEST(ScatterRules, NothingKeptIsLeftUnplaced) {
		constexpr float kFull = 30.f;
		for (int b = 1; b <= 5; ++b) {
			const float from = bandFrom(b, kFull);
			for (float d = from; d < 4.f * from; d += from * 0.05f) {
				for (int n = 0; n < 2000; ++n) {
					const float lot = (static_cast<float>(n) + 0.5f) / 2000.f;
					if (thinned(lot, d * d, kFull, 2.f) > 0.f) {
						EXPECT_TRUE(worthPlacing(lot, kFull, 1e9f, from)) << "band " << b << " lot " << lot << " at " << d << " m";
					}
				}
			}
		}
		EXPECT_TRUE(worthPlacing(0.99f, kFull, 90.f, 0.f));
		EXPECT_FALSE(worthPlacing(0.f, kFull, 50.f, 60.f));
	}

	// A band's slot holds what is worth placing in it: room for a fifth more than the share of lots kept at its nearest,
	// all of a chunk's for the first band.
	TEST(ScatterRules, ABandsSlotHoldsWhatIsWorthPlacing) {
		constexpr float kFull = 30.f;
		EXPECT_FLOAT_EQ(bandRoom(0), 1.f);
		for (int b = 1; b <= 6; ++b) {
			int worth = 0;
			constexpr int kLots = 20000;
			for (int n = 0; n < kLots; ++n) {
				worth += worthPlacing((static_cast<float>(n) + 0.5f) / kLots, kFull, 1e9f, bandFrom(b, kFull)) ? 1 : 0;
			}
			const float share = static_cast<float>(worth) / kLots;
			EXPECT_LE(share * 1.15f, bandRoom(b)) << "band " << b;
			EXPECT_LE(bandRoom(b), 1.f) << "band " << b;
		}
	}

	namespace {
		// Upright cards in the plane z = `z`, each `width` wide and `height` tall at x = `x`, two triangles each.
		struct Cards {
			std::vector<std::array<float, 3>> positions;
			std::vector<uint32_t> indices;

			void add(const float x, const float z, const float width, const float height) {
				const auto first = static_cast<uint32_t>(positions.size());
				positions.push_back({ x - width * 0.5f, 0.f, z });
				positions.push_back({ x + width * 0.5f, 0.f, z });
				positions.push_back({ x + width * 0.5f, height, z });
				positions.push_back({ x - width * 0.5f, height, z });
				for (const uint32_t i : { 0u, 1u, 2u, 0u, 2u, 3u }) {
					indices.push_back(first + i);
				}
			}
		};

		float area(const CardLevel& level) {
			float all = 0.f;
			for (size_t t = 0; t + 2 < level.indices.size(); t += 3) {
				const auto& a = level.at[level.indices[t]];
				const auto& b = level.at[level.indices[t + 1]];
				const auto& c = level.at[level.indices[t + 2]];
				const float ex = b[0] - a[0], ey = b[1] - a[1], ez = b[2] - a[2];
				const float fx = c[0] - a[0], fy = c[1] - a[1], fz = c[2] - a[2];
				const float cx = ey * fz - ez * fy, cy = ez * fx - ex * fz, cz = ex * fy - ey * fx;
				all += 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
			}
			return all;
		}
	}

	// All of the area kept: every card as it was.
	TEST(ScatterRules, AllTheCardsKeptAreAsTheyWere) {
		Cards cards;
		cards.add(0.f, 0.f, 0.1f, 1.f);
		cards.add(1.f, 0.f, 0.05f, 0.6f);
		cards.add(2.f, 0.3f, 0.2f, 0.4f);
		const auto level = cardLevel(cards.indices, cards.positions, 1.f, 1.f);
		ASSERT_EQ(level.indices.size(), cards.indices.size());
		ASSERT_EQ(level.from.size(), level.at.size());
		for (size_t i = 0; i < level.from.size(); ++i) {
			ASSERT_LT(level.from[i], cards.positions.size());
			for (int c = 0; c < 3; ++c) {
				EXPECT_NEAR(level.at[i][c], cards.positions[level.from[i]][c], 1e-5f);
			}
		}
	}

	// Every vertex of a card knows the one place the card is rooted at, the middle of its lowest edge, its tip leaning off it
	// or not.
	TEST(ScatterRules, EveryVertexKnowsItsCardsFoot) {
		Cards cards;
		cards.add(0.f, 0.f, 0.1f, 1.f);
		cards.add(1.f, 0.5f, 0.2f, 0.6f);
		cards.positions[6][0] += 0.3f; // the second leans
		cards.positions[7][2] += 0.4f;
		const auto feet = cardFeet(cards.indices, cards.positions);
		ASSERT_EQ(feet.size(), cards.positions.size());
		for (size_t v = 0; v < feet.size(); ++v) {
			EXPECT_NEAR(feet[v][0], v < 4 ? 0.f : 1.f, 1e-5f);
			EXPECT_NEAR(feet[v][1], v < 4 ? 0.f : 0.5f, 1e-5f);
		}
	}

	// The biggest cards are kept, till they hold the share of the area asked for, in the mesh's own order; the indices
	// number the level's own vertices.
	TEST(ScatterRules, TheBiggestCardsAreKept) {
		Cards cards;
		cards.add(0.f, 0.f, 0.1f, 1.f);  // area 0.1
		cards.add(1.f, 0.f, 0.1f, 4.f);  // 0.4
		cards.add(2.f, 0.f, 0.1f, 2.f);  // 0.2
		cards.add(3.f, 0.f, 0.1f, 3.f);  // 0.3
		const auto level = cardLevel(cards.indices, cards.positions, 0.45f, 0.f);
		ASSERT_EQ(level.indices.size(), 12u);
		// Their sides, centimetres.
		std::set<long> kept;
		for (const auto index : level.indices) {
			ASSERT_LT(index, level.at.size());
			kept.insert(std::lround(cards.positions[level.from[index]][0] * 100.f));
		}
		EXPECT_EQ(kept, (std::set<long>{ 95, 105, 295, 305 }));
		// In the mesh's order: the 4-metre card's first.
		EXPECT_NEAR(cards.positions[level.from[level.indices.front()]][1], 0.f, 1e-6f);
		EXPECT_NEAR(cards.positions[level.from[level.indices.front()]][0], 0.95f, 1e-5f);
	}

	// A card kept is widened about its own length by the area the ones left out held: a blade keeps its root, its length
	// and where it stands, and the level's area is the whole's again with `widen` 1, the kept cards' own with 0.
	TEST(ScatterRules, AKeptCardIsWidenedAboutItsLength) {
		Cards cards;
		cards.add(0.f, 0.f, 0.1f, 1.f);
		cards.add(1.f, 0.5f, 0.1f, 1.f);
		const auto whole = cardLevel(cards.indices, cards.positions, 0.5f, 1.f);
		const auto narrow = cardLevel(cards.indices, cards.positions, 0.5f, 0.f);
		ASSERT_EQ(whole.indices.size(), 6u);
		EXPECT_NEAR(area(whole), 0.2f, 1e-4f);
		EXPECT_NEAR(area(narrow), 0.1f, 1e-4f);
		float lowest = 1e9f, highest = -1e9f, left = 1e9f, right = -1e9f;
		for (const auto& p : whole.at) {
			lowest = (std::min)(lowest, p[1]);
			highest = (std::max)(highest, p[1]);
			left = (std::min)(left, p[0]);
			right = (std::max)(right, p[0]);
			EXPECT_NEAR(p[2], 0.f, 1e-5f);
		}
		EXPECT_NEAR(lowest, 0.f, 1e-5f);
		EXPECT_NEAR(highest, 1.f, 1e-5f);
		EXPECT_NEAR(left, -0.1f, 1e-5f);
		EXPECT_NEAR(right, 0.1f, 1e-5f);
	}

	// The registry. The run's renderer (EngineEnvironment) took the layers when it was made, none: let go for these and
	// taken again after, as it holds them.
	class ScatterRegistry : public testing::Test {
	protected:
		void SetUp() override {
			Scatter::taken(false);
			ASSERT_TRUE(Scatter::clear());
		}
		void TearDown() override {
			Scatter::clear();
			Scatter::taken(true);
		}

		static Scatter::Layer grass() {
			Scatter::Layer layer;
			layer.name = "grass";
			layer.spacing = 0.4f;
			Scatter::Kind blades;
			blades.models = { "models/none.gltf" };
			blades.size = 0.6f;
			layer.kinds = { blades };
			return layer;
		}
	};

	// A layer goes in once under its name, with kinds; never while a renderer holds the layers; cleared, it can again.
	TEST_F(ScatterRegistry, ALayerIsAddedOnceWithKinds) {
		EXPECT_TRUE(Scatter::add(grass()));
		EXPECT_FALSE(Scatter::add(grass()));
		Scatter::Layer empty;
		empty.name = "empty";
		EXPECT_FALSE(Scatter::add(empty));
		ASSERT_EQ(Scatter::layers().size(), 1u);
		EXPECT_EQ(Scatter::layers().front().name, "grass");
		Scatter::taken(true);
		auto other = grass();
		other.name = "other";
		EXPECT_FALSE(Scatter::add(other));
		EXPECT_FALSE(Scatter::clear());
		Scatter::taken(false);
		EXPECT_TRUE(Scatter::add(other));
		EXPECT_TRUE(Scatter::clear());
		EXPECT_TRUE(Scatter::layers().empty());
	}

	// A layer's spacing tuned places it again (changes() moves) only when it is another; it is never below 5 cm.
	TEST_F(ScatterRegistry, ASpacingTunedPlacesTheLayerAgain) {
		ASSERT_TRUE(Scatter::add(grass()));
		const auto before = Scatter::changes();
		Scatter::setSpacing("grass", 0.4f);
		EXPECT_EQ(Scatter::changes(), before);
		Scatter::setSpacing("grass", 0.25f);
		EXPECT_GT(Scatter::changes(), before);
		EXPECT_FLOAT_EQ(Scatter::layers().front().spacing, 0.25f);
		Scatter::setSpacing("grass", 0.f);
		EXPECT_FLOAT_EQ(Scatter::layers().front().spacing, 0.05f);
		const auto now = Scatter::changes();
		Scatter::placeAgain();
		EXPECT_GT(Scatter::changes(), now);
	}

	// A kind's distances go by its size on this screen: its own, or its models' measured where it gives none.
	TEST_F(ScatterRegistry, AKindsReachIsItsSizeOnTheScreen) {
		auto layer = grass();
		Scatter::Kind measured;
		measured.models = { "models/none.gltf" };
		measured.stands = 2.f;
		layer.kinds.push_back(measured);
		ASSERT_TRUE(Scatter::add(layer));
		Scatter::screen(kPixelsPerMetre);
		Scatter::measured({ { 0.f, 0.3f } });
		const auto numbers = Scatter::numbers();
		const auto blades = Scatter::reach("grass", 0);
		EXPECT_NEAR(blades.reach, metresAt(0.6f, kPixelsPerMetre, numbers.reachPixels), 1e-3f);
		EXPECT_NEAR(blades.full, metresAt(0.6f, kPixelsPerMetre, numbers.fullPixels), 1e-3f);
		EXPECT_NEAR(blades.fadeFrom, blades.reach * numbers.fadeFrom, 1e-3f);
		const auto other = Scatter::reach("grass", 1);
		EXPECT_NEAR(other.reach, metresAt(0.3f * 2.f, kPixelsPerMetre, numbers.reachPixels), 1e-3f);
		EXPECT_LE(other.full, other.reach);
		EXPECT_EQ(Scatter::reach("grass", 2).reach, 0.f);
		EXPECT_EQ(Scatter::reach("nothing", 0).reach, 0.f);
	}
}
