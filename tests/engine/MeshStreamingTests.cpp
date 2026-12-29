#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <numeric>
#include <random>
#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/MeshPool.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "assetsModule/modelModule/MeshStreamingPlan.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/VertexStreams.h"
#include "EngineTestFixture.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "renderModule/DeviceThread.h"
#include "rhi/RhiSwitch.h"
#include "rhi/NullRHI.h"

// Meshes' levels of detail streamed (MeshStreaming.h): the order a chain's vertices are laid in, the ranges of the shared
// buffers given out, taken back and made free by moving what is in them, the plan of which level each chain holds within a
// budget -- its coarsest among them --, and the pool as the device holds the chains through it, read back byte by byte.
namespace SFE::MeshStreamingTests {
	using MeshStreaming::Chain;
	using MeshStreaming::Clearing;
	using MeshStreaming::Fit;
	using MeshStreaming::FreeRanges;
	using MeshStreaming::Piece;
	using MeshStreaming::kMostLevels;
	using MeshStreaming::kWholePixels;
	using MeshStreaming::LevelOrder;
	using MeshStreaming::levelFor;
	using MeshStreaming::levelOrder;
	using MeshStreaming::plan;
	using MeshStreaming::PlanSettings;
	using MeshStreaming::remap;
	using MeshStreaming::Screen;

	namespace {
		constexpr float kPi = 3.14159265358979f;

		// A ball of rings x columns quads, its seam's vertices twice, with its levels of detail as a model's are made.
		Mesh<Vertex3D> ball(const int rings, const int columns, const bool levels = true) {
			Mesh<Vertex3D> mesh;
			for (int ring = 0; ring <= rings; ++ring) {
				for (int column = 0; column <= columns; ++column) {
					const float theta = kPi * static_cast<float>(ring) / static_cast<float>(rings);
					const float phi = 2.f * kPi * static_cast<float>(column % columns) / static_cast<float>(columns);
					const float across = (ring == 0 || ring == rings) ? 0.f : std::sin(theta);
					const float up = ring == 0 ? 1.f : (ring == rings ? -1.f : std::cos(theta));
					// A bumpy one, so each level strays a little further.
					const float radius = 3.f + 0.15f * std::sin(7.f * phi) * across;
					Vertex3D v;
					v.position = { radius * across * std::cos(phi), radius * up, -radius * across * std::sin(phi) };
					v.normal = { across * std::cos(phi), up, -across * std::sin(phi) };
					v.texCoords = { static_cast<float>(column) / static_cast<float>(columns), static_cast<float>(ring) / static_cast<float>(rings) };
					mesh.vertices.edit().push_back(v);
				}
			}
			const auto at = [&](const int ring, const int column) { return static_cast<uint32_t>(ring * (columns + 1) + column); };
			for (int ring = 0; ring < rings; ++ring) {
				for (int column = 0; column < columns; ++column) {
					if (ring > 0) {
						mesh.indices.insert(mesh.indices.end(), { at(ring, column), at(ring + 1, column), at(ring, column + 1) });
					}
					if (ring + 1 < rings) {
						mesh.indices.insert(mesh.indices.end(), { at(ring, column + 1), at(ring + 1, column), at(ring + 1, column + 1) });
					}
				}
			}
			if (levels) {
				buildMeshLods(mesh);
			}
			return mesh;
		}

		std::vector<const std::vector<uint32_t>*> levelsOf(const Mesh<Vertex3D>& mesh) {
			std::vector<const std::vector<uint32_t>*> levels{ &mesh.indices };
			for (const auto& level : mesh.lodIndices) {
				levels.push_back(&level);
			}
			return levels;
		}

		size_t distinct(const std::vector<uint32_t>& indices) {
			return std::set<uint32_t>(indices.begin(), indices.end()).size();
		}

		// A chain of `levels`, each coarser one 1% further off and losing nothing, taking `perLevel` bytes more for each level
		// finer than its coarsest, and `root` for that one.
		Chain chain(const uint32_t levels, const uint64_t perLevel, const float need, const float seen = 0.f, const uint32_t held = UINT32_MAX,
			const uint64_t root = 0) {
			Chain one;
			one.levels = levels;
			one.root = root;
			for (uint32_t level = 0; level + 1 < levels; ++level) {
				one.bytes[level] = perLevel * (levels - 1 - level);
			}
			for (uint32_t level = 1; level < levels; ++level) {
				one.errors[level - 1] = 0.01f * static_cast<float>(level);
			}
			one.need = need;
			one.seen = seen;
			one.held = held == UINT32_MAX ? levels - 1 : held;
			return one;
		}

		uint64_t bytesHeld(const std::vector<Chain>& chains) {
			uint64_t bytes = 0;
			for (const auto& one : chains) {
				bytes += one.held < one.levels ? one.root + one.bytes[one.held] : 0;
			}
			return bytes;
		}

		void apply(std::vector<Chain>& chains, const MeshStreaming::Plan& made) {
			for (const auto& change : made.changes) {
				chains[change.chain].held = change.level;
			}
		}

		// A frame's changes made, on the device's thread as GpuScene::upload makes them, and its list begun with what was
		// moved, as RenderSystem begins it: the bytes of the changes it began. What the workers make ready for the changes
		// begun before is waited for first, so each is made on the frame after it began.
		uint64_t frame(const uint64_t bytes = UINT64_MAX) {
			uint64_t sent = 0;
			Render::DeviceThread::run([&] {
				auto* registry = MeshVaoRegistry::instance();
				registry->streamWait();
				sent = registry->streamFrame(bytes, 2);
				auto* rhi = Engine::instance()->rhi();
				const auto cmd = rhi->beginCommandList(Render::CommandListType::Graphics);
				registry->recordMoves(cmd);
				rhi->endCommandList(cmd);
			}, "Mesh streaming test");
			return sent;
		}
	}

	// Each level is the start of the vertices and its own indices: its indices read through the order name the same
	// vertices, triangle by triangle, as the mesh's own did, and reach no further than its prefix; the coarser a level, the
	// shorter its start.
	TEST(MeshStreaming, LevelOrderLaysEveryLevelAsAStartOfTheVertices) {
		const auto mesh = ball(24, 48);
		ASSERT_GE(mesh.lodIndices.size(), 2u) << "a ball this fine has more than two levels";
		const auto levels = levelsOf(mesh);
		const LevelOrder order = levelOrder(levels, mesh.vertices.size());
		ASSERT_EQ(order.prefix.size(), levels.size());
		EXPECT_EQ(order.prefix[0], distinct(mesh.indices)) << "every vertex the full mesh uses has a place";
		EXPECT_EQ(order.vertices.size(), order.prefix[0]);
		for (size_t place = 0; place < order.vertices.size(); ++place) {
			EXPECT_EQ(order.places[order.vertices[place]], place);
		}
		for (size_t level = 0; level < levels.size(); ++level) {
			if (level + 1 < levels.size()) {
				EXPECT_GE(order.prefix[level], order.prefix[level + 1]);
			}
			std::vector<uint32_t> laid;
			remap(order, *levels[level], laid);
			ASSERT_EQ(laid.size(), levels[level]->size());
			uint32_t furthest = 0;
			for (size_t i = 0; i < laid.size(); ++i) {
				EXPECT_EQ(order.vertices[laid[i]], (*levels[level])[i]);
				furthest = (std::max)(furthest, laid[i]);
			}
			EXPECT_LT(furthest, order.prefix[level]) << "level " << level;
			// Its start holds its own vertices and the coarser levels', nothing else.
			std::set<uint32_t> named(levels[level]->begin(), levels[level]->end());
			for (size_t coarser = level + 1; coarser < levels.size(); ++coarser) {
				named.insert(levels[coarser]->begin(), levels[coarser]->end());
			}
			EXPECT_EQ(named.size(), order.prefix[level]) << "level " << level;
		}
	}

	// A chain held from level h lies in two places: its coarsest alone, and the vertices up to h's with the indices of every
	// level from the coarsest held finer down to h. Each level read where the mesh table puts it (after the indices of the
	// levels coarser than it in that place) is that level's triangles; let go of from its fine end, the rest stays as it is.
	TEST(MeshStreaming, APieceHoldsEachLevelAfterTheCoarserOnes) {
		const auto mesh = ball(16, 32);
		const auto levels = levelsOf(mesh);
		const auto count = static_cast<uint32_t>(levels.size());
		ASSERT_GE(count, 3u);
		const LevelOrder order = levelOrder(levels, mesh.vertices.size());
		for (uint32_t held = 0; held + 1 < count; ++held) {
			std::vector<uint32_t> piece;
			std::vector<uint32_t> startOf(count, 0);
			for (uint32_t level = count - 1; level-- > held;) {
				startOf[level] = static_cast<uint32_t>(piece.size());
				remap(order, *levels[level], piece);
			}
			for (uint32_t level = held; level + 1 < count; ++level) {
				for (size_t i = 0; i < levels[level]->size(); ++i) {
					const uint32_t place = piece[startOf[level] + i];
					ASSERT_LT(place, order.prefix[held]);
					EXPECT_EQ(order.vertices[place], (*levels[level])[i]);
				}
			}
			// Coarser by one: what stays is the piece's start.
			if (held + 2 < count) {
				EXPECT_EQ(startOf[held], piece.size() - levels[held]->size()) << "the finest held lies at the piece's end";
			}
		}
	}

	// An index past the vertices (none of a level's) is laid at none and reads the first.
	TEST(MeshStreaming, LevelOrderSkipsIndicesPastTheVertices) {
		const std::vector<uint32_t> full = { 0, 1, 2, 2, 1, 9 };
		const std::vector<uint32_t> coarse = { 2, 1, 0 };
		const auto order = levelOrder({ &full, &coarse }, 4);
		EXPECT_EQ(order.prefix[1], 3u);
		EXPECT_EQ(order.prefix[0], 3u);
		EXPECT_EQ(order.places[3], LevelOrder::kUnplaced);
		std::vector<uint32_t> laid;
		remap(order, full, laid);
		EXPECT_EQ(laid.back(), 0u);
		EXPECT_EQ(order.vertices[0], 2u) << "the coarsest level's first vertex first";
	}

	TEST(MeshStreaming, FreeRangesTakeTheBestFitAndJoinWhatIsGivenBack) {
		FreeRanges free;
		EXPECT_EQ(free.take(1), FreeRanges::kNone);
		EXPECT_TRUE(free.give(0, 100));
		EXPECT_EQ(free.free(), 100u);
		EXPECT_EQ(free.take(10), 0u);
		EXPECT_EQ(free.take(20), 10u);
		EXPECT_EQ(free.take(5), 30u);
		EXPECT_EQ(free.free(), 65u);
		EXPECT_EQ(free.endingAt(100), 65u);
		// Given back apart from each other: two pieces, the best fit of them taken.
		EXPECT_TRUE(free.give(10, 20));
		EXPECT_EQ(free.pieces(), 2u);
		EXPECT_EQ(free.take(15), 10u) << "the 20 fits 15 better than the 65";
		EXPECT_FALSE(free.give(40, 5)) << "part of it is free already";
		EXPECT_FALSE(free.give(0, 120)) << "part of it is free already";
		// Out now: 0-10, 10-25, 30-35. Given back, they join what is free either side.
		EXPECT_TRUE(free.give(30, 5));
		EXPECT_EQ(free.pieces(), 1u);
		EXPECT_TRUE(free.give(0, 10));
		EXPECT_EQ(free.pieces(), 2u);
		EXPECT_TRUE(free.give(10, 15));
		EXPECT_EQ(free.pieces(), 1u);
		EXPECT_EQ(free.free(), 100u);
		EXPECT_EQ(free.largest(), 100u);
		EXPECT_EQ(free.endingAt(100), 100u);
		EXPECT_EQ(free.endingAt(50), 0u);
		// The end of a range given out given back alone.
		const uint64_t first = free.take(40);
		EXPECT_TRUE(free.give(first + 30, 10));
		EXPECT_EQ(free.free(), 70u);
		EXPECT_EQ(free.pieces(), 1u);
	}

	// Ranges taken and given back at random, whole or by their ends, against a map of every unit: none given out twice, what
	// is free as the map says, its pieces the map's runs.
	TEST(MeshStreaming, FreeRangesNeverGiveOutAUnitTwice) {
		constexpr uint64_t kUnits = 4096;
		FreeRanges free;
		ASSERT_TRUE(free.give(0, kUnits));
		std::vector<bool> taken(kUnits, false);
		std::vector<std::pair<uint64_t, uint64_t>> out;
		std::mt19937 random(7);
		for (int round = 0; round < 20000; ++round) {
			const bool give = !out.empty() && (random() % 2 == 0 || free.free() < 64);
			if (give) {
				const size_t which = random() % out.size();
				auto& [first, count] = out[which];
				// The whole, or its end alone.
				const uint64_t back = random() % 3 == 0 && count > 1 ? 1 + random() % (count - 1) : count;
				const uint64_t from = first + count - back;
				ASSERT_TRUE(free.give(from, back));
				for (uint64_t u = from; u < from + back; ++u) {
					taken[u] = false;
				}
				count -= back;
				if (count == 0) {
					out.erase(out.begin() + static_cast<std::ptrdiff_t>(which));
				}
			}
			else {
				const uint64_t count = 1 + random() % 96;
				const uint64_t first = free.take(count);
				if (first == FreeRanges::kNone) {
					EXPECT_LT(free.largest(), count);
					continue;
				}
				ASSERT_LE(first + count, kUnits);
				for (uint64_t u = first; u < first + count; ++u) {
					ASSERT_FALSE(taken[u]) << "unit " << u << " given out twice";
					taken[u] = true;
				}
				out.emplace_back(first, count);
			}
			if (round % 500 == 0) {
				uint64_t freeUnits = 0;
				size_t runs = 0;
				for (uint64_t u = 0; u < kUnits; ++u) {
					freeUnits += taken[u] ? 0 : 1;
					runs += !taken[u] && (u == 0 || taken[u - 1]) ? 1 : 0;
				}
				ASSERT_EQ(free.free(), freeUnits);
				ASSERT_EQ(free.pieces(), runs);
			}
		}
	}

	// The level asked is the one the culls draw a copy of that size at: the larger on screen, the finer.
	TEST(MeshStreaming, LevelForFollowsTheCullsRule) {
		const Chain one = chain(5, 1000, 0.f);
		const Screen screen{ 2.f, 1.f };
		EXPECT_EQ(levelFor(one, 0.f, screen), 4u) << "none asks: the coarsest";
		// Level l strays 1% of the extent: drawn once 1% of the copy is under 2 pixels.
		EXPECT_EQ(levelFor(one, 40.f, screen), 4u);
		EXPECT_EQ(levelFor(one, 150.f, screen), 1u);
		EXPECT_EQ(levelFor(one, 300.f, screen), 0u);
		uint32_t last = kMostLevels;
		for (float pixels = 1.f; pixels < 1000.f; pixels *= 1.3f) {
			const uint32_t level = levelFor(one, pixels, screen);
			EXPECT_LE(level, last);
			last = level;
		}
	}

	// A copy that asks for its full level whatever its size (kWholePixels: the ground within the square drawn dense, the
	// glass) gets it even where the coarser levels stray by nothing -- flat ground's, which any finite pixels take at the
	// coarsest -- and keeps it while the unseen give way only part of the way.
	TEST(MeshStreaming, AWholeAskHoldsTheFullLevelOfAFlatChain) {
		Chain flat = chain(5, 1000, 0.f);
		flat.errors.fill(0.f);
		const Screen screen{ 2.f, 1.f };
		EXPECT_EQ(levelFor(flat, 1.0e30f, screen), 4u) << "a flat chain at any finite size: its coarsest";
		EXPECT_EQ(levelFor(flat, kWholePixels, screen), 0u);
		flat.need = kWholePixels;
		EXPECT_EQ(MeshStreaming::wantedLevel(flat, {}, screen), 0u);
		EXPECT_EQ(MeshStreaming::wantedLevel(flat, { 1.f, 0.5f }, screen), 0u) << "the unseen halved: still whole";
		EXPECT_EQ(MeshStreaming::wantedLevel(flat, { 1.f, 0.f }, screen), 4u) << "none of the unseen held: the coarsest";
	}

	// All that is asked fits: each chain to the level its copies ask, nothing let go of that is asked.
	TEST(MeshStreaming, PlanHoldsWhatIsAskedWhenItFits) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f, 400.f), chain(4, 1000, 120.f), chain(4, 1000, 0.f) };
		PlanSettings settings;
		settings.budget = 1u << 20;
		const auto made = plan(chains, settings, {}, 0.0);
		EXPECT_FLOAT_EQ(made.fit.seen, 1.f);
		EXPECT_FLOAT_EQ(made.fit.unseen, 1.f);
		EXPECT_FALSE(made.over);
		apply(chains, made);
		EXPECT_EQ(chains[0].held, 0u);
		EXPECT_EQ(chains[1].held, levelFor(chains[1], 120.f, settings.screen));
		EXPECT_EQ(chains[2].held, 3u);
		EXPECT_EQ(made.asked, bytesHeld(chains));
	}

	// Short of room the copies not seen give way first: the seen chain keeps the level its copies ask, the unseen one is
	// held coarser.
	TEST(MeshStreaming, PlanLetsTheUnseenGiveWayFirst) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f, 400.f), chain(4, 1000, 400.f) };
		PlanSettings settings;
		settings.budget = 4000;
		const auto made = plan(chains, settings, {}, 0.0);
		EXPECT_FLOAT_EQ(made.fit.seen, 1.f);
		EXPECT_LT(made.fit.unseen, 1.f);
		apply(chains, made);
		EXPECT_EQ(chains[0].held, 0u);
		EXPECT_GT(chains[1].held, 0u);
		EXPECT_LE(bytesHeld(chains), settings.budget);
		// Smaller still: the seen give way too, each a level coarser by the same share.
		chains = { chain(4, 1000, 400.f, 400.f), chain(4, 1000, 400.f, 400.f) };
		settings.budget = 2000;
		const auto tight = plan(chains, settings, {}, 0.0);
		EXPECT_LT(tight.fit.seen, 1.f);
		EXPECT_FLOAT_EQ(tight.fit.unseen, 0.f);
		apply(chains, tight);
		EXPECT_LE(bytesHeld(chains), settings.budget);
		EXPECT_EQ(chains[0].held, chains[1].held) << "alike copies, alike levels";
	}

	// Levels no longer asked for stay while there is room, `keepSeconds`; past it, or as soon as the room is needed, they go,
	// those asked for longest ago first.
	TEST(MeshStreaming, PlanKeepsWhatIsNoLongerAskedWhileThereIsRoom) {
		PlanSettings settings;
		settings.budget = 1u << 20;
		settings.keepSeconds = 10.0;
		std::vector<Chain> chains = { chain(4, 1000, 0.f, 0.f, 0), chain(4, 1000, 0.f, 0.f, 0) };
		chains[0].wanted = 5.0;
		chains[1].wanted = 1.0;
		EXPECT_TRUE(plan(chains, settings, {}, 8.0).changes.empty()) << "asked for within keepSeconds, and room";
		const auto stale = plan(chains, settings, {}, 12.0);
		ASSERT_EQ(stale.changes.size(), 1u);
		EXPECT_EQ(stale.changes[0].chain, 1u) << "the one asked for longest ago";
		EXPECT_EQ(stale.changes[0].level, 3u);
		// Room needed by a third: let go of at once, the longest unasked first, as much as it needs.
		chains.push_back(chain(4, 1000, 400.f, 400.f));
		settings.budget = 7000;
		const auto made = plan(chains, settings, {}, 8.0);
		ASSERT_GE(made.changes.size(), 2u);
		EXPECT_EQ(made.changes[0].chain, 1u);
		EXPECT_EQ(made.changes[0].level, 3u);
		EXPECT_EQ(made.changes.back().chain, 2u);
		EXPECT_EQ(made.changes.back().level, 0u);
		apply(chains, made);
		EXPECT_LE(bytesHeld(chains), settings.budget);
		EXPECT_EQ(chains[0].held, 0u) << "the other one kept: the third fits beside it";
	}

	// What draws a chain by itself holds it at its level whatever the budget; the plan says when that alone is past it.
	TEST(MeshStreaming, PlanHoldsThePinnedPastTheBudget) {
		std::vector<Chain> chains = { chain(4, 1000, 0.f), chain(4, 1000, 400.f, 400.f) };
		chains[0].pinned = 0;
		PlanSettings settings;
		settings.budget = 1000;
		const auto made = plan(chains, settings, {}, 0.0);
		EXPECT_TRUE(made.over);
		apply(chains, made);
		EXPECT_EQ(chains[0].held, 0u);
		EXPECT_EQ(chains[1].held, 3u) << "every other at its coarsest";
	}

	// The finer levels sent the seen first, then those most levels short, then the largest on screen.
	TEST(MeshStreaming, PlanSendsTheSeenFirst) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f), chain(4, 1000, 400.f, 400.f), chain(4, 1000, 150.f) };
		PlanSettings settings;
		settings.budget = 1u << 20;
		const auto made = plan(chains, settings, {}, 0.0);
		ASSERT_EQ(made.changes.size(), 3u);
		EXPECT_EQ(made.changes[0].chain, 1u);
		EXPECT_EQ(made.changes[1].chain, 0u);
		EXPECT_EQ(made.changes[2].chain, 2u);
	}

	// Many chains, needs and budgets at random, planned again and again as they are made: what is held never passes the
	// budget (nothing pinned), the seen are never coarser for the unseen's sake, and a plan of what was just made changes
	// nothing.
	TEST(MeshStreaming, PlanStaysWithinTheBudgetUnderStress) {
		std::mt19937 random(11);
		std::uniform_real_distribution<float> pixels(0.f, 600.f);
		std::vector<Chain> chains;
		for (int i = 0; i < 300; ++i) {
			const uint32_t levels = 2 + random() % (kMostLevels - 1);
			const uint64_t perLevel = 1000 + random() % 200000;
			const float need = random() % 4 == 0 ? 0.f : pixels(random);
			const float seen = random() % 2 == 0 ? need * std::uniform_real_distribution<float>(0.f, 1.f)(random) : 0.f;
			chains.push_back(chain(levels, perLevel, need, seen));
		}
		uint64_t whole = 0;
		for (const auto& one : chains) {
			whole += one.bytes[0];
		}
		Fit last;
		double now = 0.0;
		for (int round = 0; round < 60; ++round) {
			PlanSettings settings;
			settings.budget = whole * (random() % 100) / 100;
			settings.keepSeconds = 2.0;
			// The copies move: a few chains asked anew each round.
			for (int i = 0; i < 20; ++i) {
				auto& one = chains[random() % chains.size()];
				one.need = pixels(random);
				one.seen = random() % 2 == 0 ? one.need : 0.f;
			}
			for (auto& one : chains) {
				if (MeshStreaming::wantedLevel(one, {}, settings.screen) <= one.held) {
					one.wanted = now;
				}
			}
			const auto made = plan(chains, settings, last, now);
			last = made.fit;
			apply(chains, made);
			ASSERT_LE(bytesHeld(chains), settings.budget) << "round " << round;
			ASSERT_LE(made.asked, settings.budget) << "round " << round;
			if (made.fit.seen < 1.f) {
				EXPECT_FLOAT_EQ(made.fit.unseen, 0.f) << "the seen give way only once the unseen have";
			}
			const auto again = plan(chains, settings, last, now);
			EXPECT_TRUE(again.changes.empty()) << "round " << round << ": " << again.changes.size() << " changes";
			now += 0.5;
		}
	}

	// Short of room the coarsest levels of the chains none asks for go too, those asked for longest ago first, as many as the
	// finer levels asked for need; the chains asked for keep theirs.
	TEST(MeshStreaming, PlanLetsGoOfTheRootsNoneAsksFor) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f, 400.f, UINT32_MAX, 500), chain(4, 1000, 0.f, 0.f, UINT32_MAX, 500),
			chain(4, 1000, 0.f, 0.f, UINT32_MAX, 500), chain(4, 1000, 40.f, 0.f, UINT32_MAX, 500) };
		chains[1].wanted = 4.0;
		chains[1].asked = 4.0;
		chains[2].wanted = 2.0;
		chains[2].asked = 2.0;
		PlanSettings settings;
		// The first at its finest and the fourth at its coarsest: 3500 + 500; one of the others' roots beside them.
		settings.budget = 4500;
		const auto made = plan(chains, settings, {}, 5.0);
		EXPECT_FALSE(made.over);
		EXPECT_FLOAT_EQ(made.fit.seen, 1.f);
		apply(chains, made);
		EXPECT_EQ(chains[0].held, 0u);
		EXPECT_EQ(chains[1].held, 3u) << "asked for last: kept";
		EXPECT_EQ(chains[2].held, 4u) << "asked for longest ago: let go of";
		EXPECT_EQ(chains[3].held, 3u);
		EXPECT_LE(bytesHeld(chains), settings.budget);
		EXPECT_EQ(made.bare, 1u);
		EXPECT_EQ(made.roots, 1500u);
		// Let go of first, so the room is there when the finer ones come.
		ASSERT_FALSE(made.changes.empty());
		EXPECT_EQ(made.changes.front().chain, 2u);
	}

	// Where even the coarsest levels asked for are past the budget, they are held all the same -- a chain asked for holding
	// none takes its coarsest back first --, the finer ones let go of, every chain none asks for let go of, and the plan
	// says it is over.
	TEST(MeshStreaming, PlanHoldsTheRootsAskedForPastTheBudget) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f, 400.f, 0, 2000), chain(4, 1000, 300.f, 0.f, 4, 2000),
			chain(4, 1000, 0.f, 0.f, 3, 2000) };
		PlanSettings settings;
		settings.budget = 3000;
		const auto made = plan(chains, settings, {}, 0.0);
		EXPECT_TRUE(made.over);
		EXPECT_EQ(made.least, 4000u) << "the roots of the two asked for";
		apply(chains, made);
		EXPECT_EQ(chains[0].held, 3u);
		EXPECT_EQ(chains[1].held, 3u) << "asked for and holding none: its coarsest whatever the budget";
		EXPECT_EQ(chains[2].held, 4u);
		EXPECT_EQ(bytesHeld(chains), made.least);
		EXPECT_EQ(made.bare, 1u);
		// As it is now, nothing to change.
		EXPECT_TRUE(plan(chains, settings, made.fit, 0.0).changes.empty());
	}

	// The coarsest levels let go of come back once all that is asked for is held and each fits well inside the budget
	// (lowerAt), those asked for last first.
	TEST(MeshStreaming, PlanTakesTheRootsBackOnceTheyFitWellInside) {
		std::vector<Chain> chains = { chain(4, 1000, 400.f, 400.f, 0, 500), chain(4, 1000, 0.f, 0.f, 4, 500),
			chain(4, 1000, 0.f, 0.f, 4, 500), chain(4, 1000, 0.f, 0.f, 4, 500) };
		chains[1].asked = 1.0;
		chains[2].asked = 3.0;
		chains[3].asked = 2.0;
		PlanSettings settings;
		settings.lowerAt = 0.9f;
		// Held: 3500. Well inside 5100: 4590, two roots more.
		settings.budget = 5100;
		const auto made = plan(chains, settings, { 1.f, 1.f }, 5.0);
		apply(chains, made);
		EXPECT_EQ(chains[2].held, 3u) << "asked for last";
		EXPECT_EQ(chains[3].held, 3u);
		EXPECT_EQ(chains[1].held, 4u) << "past well inside";
		EXPECT_EQ(made.bare, 1u);
		EXPECT_TRUE(plan(chains, settings, made.fit, 5.0).changes.empty()) << "as it is now, nothing to change";
	}

	// Many chains with coarsest levels of their own, asked for and not at random, planned again and again as they are made:
	// what is held never passes the budget unless even the least asked for does (then it is that), a chain asked for always
	// holds its coarsest, and a plan of what was just made changes nothing.
	TEST(MeshStreaming, PlanWithRootsStaysWithinTheBudgetUnderStress) {
		std::mt19937 random(13);
		std::uniform_real_distribution<float> pixels(0.f, 600.f);
		std::vector<Chain> chains;
		for (int i = 0; i < 300; ++i) {
			const uint32_t levels = 2 + random() % (kMostLevels - 1);
			const uint64_t perLevel = 1000 + random() % 200000;
			const float need = random() % 3 == 0 ? 0.f : pixels(random);
			const float seen = random() % 2 == 0 ? need * std::uniform_real_distribution<float>(0.f, 1.f)(random) : 0.f;
			chains.push_back(chain(levels, perLevel, need, seen, UINT32_MAX, 500 + random() % 50000));
		}
		uint64_t whole = 0;
		for (const auto& one : chains) {
			whole += one.root + one.bytes[0];
		}
		Fit last;
		double now = 0.0;
		size_t overs = 0;
		size_t releases = 0;
		for (int round = 0; round < 80; ++round) {
			PlanSettings settings;
			settings.budget = whole * (random() % 100) / 100;
			settings.keepSeconds = 2.0;
			for (int i = 0; i < 20; ++i) {
				auto& one = chains[random() % chains.size()];
				one.need = random() % 3 == 0 ? 0.f : pixels(random);
				one.seen = random() % 2 == 0 ? one.need : 0.f;
			}
			for (auto& one : chains) {
				if (MeshStreaming::wantedLevel(one, {}, settings.screen) <= one.held) {
					one.wanted = now;
				}
				if (one.askedNow()) {
					one.asked = now;
				}
			}
			const auto made = plan(chains, settings, last, now);
			last = made.fit;
			for (const auto& change : made.changes) {
				releases += change.level >= chains[change.chain].levels && chains[change.chain].held < chains[change.chain].levels ? 1 : 0;
			}
			apply(chains, made);
			if (made.over) {
				++overs;
				ASSERT_EQ(bytesHeld(chains), made.least) << "round " << round;
			}
			else {
				ASSERT_LE(bytesHeld(chains), settings.budget) << "round " << round;
			}
			for (size_t i = 0; i < chains.size(); ++i) {
				if (chains[i].askedNow()) {
					ASSERT_LT(chains[i].held, chains[i].levels) << "round " << round << ": chain " << i << " asked for, holding none";
				}
			}
			const auto again = plan(chains, settings, last, now);
			EXPECT_TRUE(again.changes.empty()) << "round " << round << ": " << again.changes.size() << " changes";
			now += 0.5;
		}
		EXPECT_GT(overs, 0u) << "some budgets are below the roots asked for";
		EXPECT_GT(releases, 0u) << "some roots let go of";
	}

	// The scene's far forms let show more while even the least asked is past the budget, and back once it fits well inside:
	// for a scene whose least asked falls as the far forms show more, it settles inside the budget without going back and
	// forth, and goes back to 1 once the scene asks less.
	TEST(MeshStreaming, PressureSettlesInsideTheBudget) {
		PlanSettings settings;
		settings.budget = 1000;
		settings.lowerAt = 0.9f;
		MeshStreaming::Plan made;
		made.over = true;
		made.least = 2000;
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(1.f, made, settings, 16.f), 1.25f);
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(15.f, made, settings, 16.f), 16.f) << "no more than the most";
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(3.f, made, settings, 1.f), 1.f) << "1: never";
		made.over = false;
		made.least = 950;
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(2.f, made, settings, 16.f), 2.f) << "inside, not well inside: as it is";
		made.least = 800;
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(2.2f, made, settings, 16.f), 2.f);
		EXPECT_FLOAT_EQ(MeshStreaming::pressureAfter(1.05f, made, settings, 16.f), 1.f);
		for (const double asks : { 1500.0, 3000.0, 9000.0, 14000.0 }) {
			float pressure = 1.f;
			std::vector<float> seen;
			for (int step = 0; step < 60; ++step) {
				made.least = static_cast<uint64_t>(asks / pressure);
				made.over = made.least > settings.budget;
				pressure = MeshStreaming::pressureAfter(pressure, made, settings, 16.f);
				seen.push_back(pressure);
			}
			EXPECT_LE(asks / pressure, static_cast<double>(settings.budget)) << asks;
			for (size_t i = 40; i < seen.size(); ++i) {
				EXPECT_FLOAT_EQ(seen[i], seen.back()) << asks << ": settled, step " << i;
			}
			// The scene asks less: back to as the threshold says.
			for (int step = 0; step < 60; ++step) {
				made.least = static_cast<uint64_t>(300.0 / pressure);
				made.over = false;
				pressure = MeshStreaming::pressureAfter(pressure, made, settings, 16.f);
			}
			EXPECT_FLOAT_EQ(pressure, 1.f) << asks;
		}
	}

	TEST(MeshStreaming, FreeRangesTakeAGivenPlaceOrTheFirst) {
		FreeRanges free;
		ASSERT_TRUE(free.give(10, 100));
		EXPECT_TRUE(free.takeAt(40, 10));
		EXPECT_EQ(free.pieces(), 2u);
		EXPECT_EQ(free.free(), 90u);
		EXPECT_FALSE(free.takeAt(45, 2)) << "taken already";
		EXPECT_FALSE(free.takeAt(35, 10)) << "reaches into what is taken";
		EXPECT_FALSE(free.takeAt(0, 5)) << "never given";
		EXPECT_TRUE(free.takeAt(10, 30)) << "the whole of a range";
		EXPECT_EQ(free.pieces(), 1u);
		EXPECT_TRUE(free.takeAt(50, 0));
		ASSERT_TRUE(free.give(10, 20));
		EXPECT_EQ(free.takeFirst(5), 10u) << "nearest the start, not the best fit";
		EXPECT_EQ(free.takeFirst(60), 50u) << "the first long enough";
		EXPECT_EQ(free.takeFirst(100), FreeRanges::kNone);
	}

	namespace {
		// A buffer of `units` laid at random: free ranges, pieces that may move, and units of neither (what stays where it is).
		struct Laid {
			FreeRanges free;
			std::vector<Piece> pieces;
			std::vector<int> owner; // by unit: -1 free, -2 neither, else the piece
		};
		Laid layOut(std::mt19937& random, const uint64_t units) {
			Laid laid;
			laid.owner.assign(units, -1);
			uint64_t at = 0;
			while (at < units) {
				const uint64_t count = (std::min)(units - at, uint64_t{ 1 } + random() % 40);
				const uint32_t kind = random() % 10;
				if (kind < 3) {
					laid.free.give(at, count);
				}
				else if (kind < 9) {
					for (uint64_t u = at; u < at + count; ++u) {
						laid.owner[u] = static_cast<int>(laid.pieces.size());
					}
					laid.pieces.push_back({ at, count });
				}
				else {
					for (uint64_t u = at; u < at + count; ++u) {
						laid.owner[u] = -2;
					}
				}
				at += count;
			}
			// Listed out of the order they lie.
			std::vector<size_t> order(laid.pieces.size());
			std::iota(order.begin(), order.end(), size_t{ 0 });
			std::shuffle(order.begin(), order.end(), random);
			std::vector<Piece> shuffled;
			std::vector<int> renamed(laid.pieces.size());
			for (size_t i = 0; i < order.size(); ++i) {
				shuffled.push_back(laid.pieces[order[i]]);
				renamed[order[i]] = static_cast<int>(i);
			}
			for (auto& owner : laid.owner) {
				owner = owner >= 0 ? renamed[static_cast<size_t>(owner)] : owner;
			}
			laid.pieces = std::move(shuffled);
			return laid;
		}

		// A clearing made as it says: each piece moved goes to units free before, outside the stretch, none over another;
		// after it every unit of the stretch is free or was a piece moved out.
		void expectClears(const Laid& laid, const Clearing& made, const char* what, const int round) {
			ASSERT_EQ(made.moved.size(), made.to.size());
			auto owner = laid.owner;
			uint64_t units = 0;
			for (size_t k = 0; k < made.moved.size(); ++k) {
				const auto& piece = laid.pieces[made.moved[k]];
				units += piece.count;
				for (uint64_t u = made.to[k]; u < made.to[k] + piece.count; ++u) {
					ASSERT_LT(u, owner.size());
					ASSERT_EQ(owner[u], -1) << what << " round " << round << ": a piece moved onto what is not free";
					ASSERT_TRUE(u < made.first || u >= made.first + made.count) << what << " round " << round << ": moved into the stretch";
					owner[u] = -3;
				}
			}
			EXPECT_EQ(units, made.units);
			std::set<size_t> moved(made.moved.begin(), made.moved.end());
			EXPECT_EQ(moved.size(), made.moved.size()) << "a piece moved twice";
			for (uint64_t u = made.first; u < made.first + made.count; ++u) {
				const int one = laid.owner[u];
				ASSERT_TRUE(one == -1 || (one >= 0 && moved.count(static_cast<size_t>(one)) == 1))
					<< what << " round " << round << ": unit " << u << " left in the stretch";
			}
		}
	}

	// A stretch of at least the length asked made free by moving the pieces in it to free ranges outside it; none where no
	// such stretch is -- checked against every stretch of whole free ranges and pieces there is.
	TEST(MeshStreaming, ClearingMakesAStretchFree) {
		std::mt19937 random(17);
		size_t made = 0;
		for (int round = 0; round < 300; ++round) {
			const Laid laid = layOut(random, 600);
			const uint64_t count = 1 + random() % 120;
			const Clearing clearing = MeshStreaming::clearing(laid.free, laid.pieces, count);
			if (clearing.first == FreeRanges::kNone) {
				continue;
			}
			++made;
			ASSERT_GE(clearing.count, count) << "round " << round;
			expectClears(laid, clearing, "clearing", round);
		}
		EXPECT_GT(made, 30u);
		// A free range long enough: nothing moved.
		FreeRanges free;
		free.give(0, 50);
		free.give(200, 300);
		const Clearing none = MeshStreaming::clearing(free, { { 50, 150 } }, 250);
		EXPECT_EQ(none.first, 200u);
		EXPECT_TRUE(none.moved.empty());
		// The fewest units moved: the 130 alone frees enough with the free range after it, the 20 before it stays.
		FreeRanges two;
		two.give(0, 200);
		two.give(350, 300);
		const Clearing one = MeshStreaming::clearing(two, { { 200, 20 }, { 220, 130 } }, 420);
		ASSERT_NE(one.first, FreeRanges::kNone);
		EXPECT_EQ(one.first, 220u);
		EXPECT_EQ(one.units, 130u);
		ASSERT_EQ(one.to.size(), 1u);
		EXPECT_LT(one.to[0], 200u);
	}

	// A buffer laid again: what stays where it is, every piece laid around it with none over another or past the room, the
	// room as long as asked and with the free range asked after the last piece; each piece in the first free range it fit
	// when its turn came, the largest first, so no free range before it is as long as it -- what is free gathers at the end.
	TEST(MeshStreaming, LayAgainPacksAroundWhatStays) {
		std::mt19937 random(19);
		for (int round = 0; round < 300; ++round) {
			const Laid laid = layOut(random, 600);
			std::vector<Piece> fixed;
			for (uint64_t u = 0; u < laid.owner.size();) {
				uint64_t end = u;
				while (end < laid.owner.size() && laid.owner[end] == -2) {
					++end;
				}
				if (end > u) {
					fixed.push_back({ u, end - u });
				}
				u = end + 1;
			}
			std::vector<uint64_t> sizes;
			for (const auto& piece : laid.pieces) {
				// Some grow as a change on its way writes their rest, some hold none any more.
				const uint32_t kind = random() % 5;
				sizes.push_back(kind == 0 ? piece.count + random() % 30 : kind == 1 ? 0 : piece.count);
			}
			const uint64_t want = random() % 2 ? 0 : 300 + random() % 600;
			const uint64_t ask = random() % 3 ? 0 : 1 + random() % 200;
			const auto made = MeshStreaming::layAgain(fixed, sizes, want, ask);
			ASSERT_EQ(made.at.size(), sizes.size());
			ASSERT_GE(made.room, want) << "round " << round;
			std::vector<int> owner(made.room, -1);
			for (const auto& range : fixed) {
				for (uint64_t u = range.first; u < range.first + range.count; ++u) {
					ASSERT_LT(u, owner.size()) << "round " << round << ": what stays past the room";
					owner[u] = -2;
				}
			}
			uint64_t end = 0;
			for (const auto& range : fixed) {
				end = (std::max)(end, range.first + range.count);
			}
			for (size_t i = 0; i < sizes.size(); ++i) {
				for (uint64_t u = made.at[i]; u < made.at[i] + sizes[i]; ++u) {
					ASSERT_LT(u, owner.size()) << "round " << round << ": a piece past the room";
					ASSERT_EQ(owner[u], -1) << "round " << round << ": a piece over another, or over what stays";
					owner[u] = static_cast<int>(i);
				}
				if (sizes[i] > 0) {
					end = (std::max)(end, made.at[i] + sizes[i]);
				}
			}
			EXPECT_GE(made.room, end + ask) << "round " << round << ": no room asked for after the last piece";
			EXPECT_EQ(made.room, (std::max)(want, end + ask)) << "round " << round << ": longer than it needs to be";
			// The free ranges are the units nothing is laid in.
			uint64_t free = 0;
			for (const auto& [first, count] : made.free.ranges()) {
				for (uint64_t u = first; u < first + count; ++u) {
					ASSERT_LT(u, owner.size());
					ASSERT_EQ(owner[u], -1) << "round " << round << ": a unit laid in is free";
				}
				free += count;
			}
			EXPECT_EQ(free, static_cast<uint64_t>(std::count(owner.begin(), owner.end(), -1))) << "round " << round;
			for (size_t i = 0; i < sizes.size(); ++i) {
				if (sizes[i] == 0) {
					continue;
				}
				for (const auto& [first, count] : made.free.ranges()) {
					if (first < made.at[i]) {
						EXPECT_LT(count, sizes[i]) << "round " << round << ": a piece laid past a free range it fits";
					}
				}
			}
		}
		// Nothing to lay: the room asked for, all of it free.
		const auto none = MeshStreaming::layAgain({}, {}, 100, 0);
		EXPECT_EQ(none.room, 100u);
		EXPECT_EQ(none.free.free(), 100u);
	}

	namespace {
		// The None backend's buffers keep what is written into them while a pool test runs, so what the pool wrote and moved is
		// read back as the device would read it.
		struct Kept {
			Render::NullRHI* rhi = dynamic_cast<Render::NullRHI*>(static_cast<Render::RhiSwitch*>(Engine::instance()->rhi())->device());
			Kept() {
				if (rhi) {
					rhi->keepContents(true);
				}
			}
			~Kept() {
				if (rhi) {
					rhi->keepContents(false);
				}
			}
		};

		template <class T>
		std::vector<T> readBack(Render::NullRHI& rhi, const Render::BufferHandle buffer, const uint64_t first, const uint64_t count) {
			const auto bytes = rhi.contents(buffer, first * sizeof(T), count * sizeof(T));
			std::vector<T> out(bytes.size() / sizeof(T));
			if (!out.empty()) {
				std::memcpy(out.data(), bytes.data(), out.size() * sizeof(T));
			}
			return out;
		}

		// Every level a chain holds read where its entries say, as a draw reads it: each of its indices names, from the entry's
		// first vertex, a vertex with the place and the texture's coordinates of the one the mesh's own level names there. The
		// levels finer than held are not read (the culls draw none of them); a chain holding none has entries pointing nowhere.
		void expectReadsFrom(Render::NullRHI& rhi, const Mesh<Vertex3D>& mesh, const std::vector<GpuMesh>& table,
			const std::array<Render::BufferHandle, VertexStreams::kCount>& streams, const Render::BufferHandle indexBuffer, const char* when) {
			const auto levels = levelsOf(mesh);
			const auto count = static_cast<uint32_t>(levels.size());
			ASSERT_EQ(table.size(), count) << when;
			const uint32_t held = table[0].lodHeld;
			ASSERT_LE(held, count) << when;
			if (held == count) {
				for (const auto& entry : table) {
					EXPECT_EQ(entry.firstVertex, 0u) << when;
					EXPECT_EQ(entry.firstIndex, 0u) << when;
				}
				return;
			}
			const auto places = readBack<VertexStreams::Place>(rhi, streams[VertexStreams::kPlace], table[held].firstVertex, table[held].vertexCount);
			ASSERT_EQ(places.size(), table[held].vertexCount) << when;
			for (uint32_t level = held; level < count; ++level) {
				const auto& entry = table[level];
				const auto indices = readBack<uint32_t>(rhi, indexBuffer, entry.firstIndex, entry.indexCount);
				ASSERT_EQ(indices.size(), levels[level]->size()) << when << ", level " << level;
				for (size_t i = 0; i < indices.size(); ++i) {
					ASSERT_LT(indices[i], entry.vertexCount) << when << ", level " << level;
					const auto& place = places[indices[i]];
					const auto& own = mesh.vertices.read()[(*levels[level])[i]];
					ASSERT_EQ(place.position[0], own.position.x) << when << ", level " << level << ", index " << i;
					ASSERT_EQ(place.position[1], own.position.y) << when << ", level " << level << ", index " << i;
					ASSERT_EQ(place.position[2], own.position.z) << when << ", level " << level << ", index " << i;
					ASSERT_EQ(place.texCoords[0], own.texCoords.x) << when << ", level " << level << ", index " << i;
					ASSERT_EQ(place.texCoords[1], own.texCoords.y) << when << ", level " << level << ", index " << i;
				}
			}
		}
		// As the registry has it now: its table, the frame's buffers.
		void expectReads(Render::NullRHI& rhi, const Mesh<Vertex3D>& mesh, const uint32_t id, const char* when) {
			auto* registry = MeshVaoRegistry::instance();
			const auto table = registry->meshTable(id, static_cast<uint32_t>(levelsOf(mesh).size()));
			expectReadsFrom(rhi, mesh, table, registry->vertexBuffers(), registry->indexBuffer(), when);
		}

		// A mesh held whole read where `entry` says, from the buffers `bound`: each index names a vertex with the place and
		// the texture's coordinates of the mesh's own.
		void expectWholeReads(Render::NullRHI& rhi, const Mesh<Vertex3D>& mesh, const GpuMesh& entry,
			const std::array<Render::BufferHandle, VertexStreams::kCount>& bound, const Render::BufferHandle indexBuffer, const char* when) {
			ASSERT_EQ(entry.indexCount, mesh.indices.size()) << when;
			ASSERT_EQ(entry.vertexCount, mesh.vertices.size()) << when;
			const auto places = readBack<VertexStreams::Place>(rhi, bound[VertexStreams::kPlace], entry.firstVertex, entry.vertexCount);
			const auto indices = readBack<uint32_t>(rhi, indexBuffer, entry.firstIndex, entry.indexCount);
			ASSERT_EQ(places.size(), mesh.vertices.size()) << when;
			ASSERT_EQ(indices.size(), mesh.indices.size()) << when;
			for (size_t i = 0; i < indices.size(); ++i) {
				ASSERT_EQ(indices[i], mesh.indices[i]) << when << ", index " << i;
				const auto& own = mesh.vertices.read()[indices[i]];
				ASSERT_EQ(places[indices[i]].position[0], own.position.x) << when << ", index " << i;
				ASSERT_EQ(places[indices[i]].position[1], own.position.y) << when << ", index " << i;
				ASSERT_EQ(places[indices[i]].position[2], own.position.z) << when << ", index " << i;
				ASSERT_EQ(places[indices[i]].texCoords[0], own.texCoords.x) << when << ", index " << i;
			}
		}

		// A chain whose coarsest level is its whole mesh again, so its root takes as much room as the mesh: a few of them
		// make the buffers larger.
		// The meshes the tests put up, kept for the whole run as the engine keeps every mesh it puts up (a model read again
		// keeps the one it replaces, AssetsManager::replaceAsset): the registry knows a mesh by its address for good, so one
		// let go of and another made where it lay would be taken for it -- and read as the first.
		Mesh<Vertex3D>& lasting(Mesh<Vertex3D> mesh) {
			static std::deque<Mesh<Vertex3D>> kept;
			return kept.emplace_back(std::move(mesh));
		}
		std::vector<Mesh<Vertex3D>>& lasting(std::vector<Mesh<Vertex3D>> meshes) {
			static std::deque<std::vector<Mesh<Vertex3D>>> kept;
			return kept.emplace_back(std::move(meshes));
		}

		Mesh<Vertex3D> heavyRoot(const int rings) {
			auto mesh = ball(rings, 2 * rings, false);
			mesh.lodIndices = { mesh.indices };
			mesh.lodErrors = { 0.f };
			mesh.lodLost = { 0.f };
			return mesh;
		}

		// A mesh held whole: no levels.
		Mesh<Vertex3D> wholeBall(const int rings) {
			return ball(rings, 2 * rings, false);
		}

		// As many heavy chains as make the vertices' free room too short for their roots together.
		std::vector<Mesh<Vertex3D>> pastTheFreeRoom() {
			const auto status = MeshVaoRegistry::instance()->streamStatus();
			std::vector<Mesh<Vertex3D>> meshes;
			uint64_t vertices = 0;
			while (vertices * MeshVaoRegistry::kVertexBytes <= status.freeBytes && meshes.size() < 400) {
				meshes.push_back(heavyRoot(100));
				vertices += MeshVaoRegistry::roomAtLoad(meshes.back()).first;
			}
			return meshes;
		}

		// The changes begun made, and the frames in flight after them done, so nothing is on its way and what was let go of
		// is given back.
		void settle() {
			for (int i = 0; i < 64 && MeshVaoRegistry::instance()->streamPending() > 0; ++i) {
				frame();
			}
			for (int i = 0; i < 4; ++i) {
				frame();
			}
			// And the buffers made anew by a worker, begun in the last of them, put in place.
			for (int i = 0; i < 8 && MeshVaoRegistry::instance()->streamStatus().remaking; ++i) {
				frame();
			}
		}

		// What the buffers hold, nothing on its way: every unit given out once -- to what is held whole, a chain's piece,
		// what was let go of and is still read, or the free.
		void expectAccounted(const char* when) {
			const auto status = MeshVaoRegistry::instance()->streamStatus();
			EXPECT_EQ(status.onTheirWay, 0u) << when;
			EXPECT_EQ(status.capacityBytes, status.wholeBytes + status.rootBytes + status.streamedBytes + status.retiredBytes + status.freeBytes)
				<< when;
		}
	}

	// The pool as the device holds a streamed chain (MeshVaoRegistry, on the tests' None backend, driven by hand so the
	// engine's own plan does not run in between): its coarsest level alone at first; each level's entry where its indices
	// are, read back as the device reads them; finer once a worker has made it ready, coarser at once, none at all and back;
	// what is let go of given back once no frame in flight reads it; a chain held by what draws it by itself left as it is.
	TEST(MeshStreaming, PoolHoldsAChainAsAsked) {
		ASSERT_TRUE(MeshStreaming::on());
		Kept kept;
		ASSERT_NE(kept.rhi, nullptr) << "the tests run on the None backend";
		auto& mesh = lasting(ball(24, 48));
		const auto levels = levelsOf(mesh);
		const auto count = static_cast<uint32_t>(levels.size());
		ASSERT_GE(count, 3u);
		ASSERT_LT(count, kMostLevels);
		const LevelOrder order = levelOrder(levels, mesh.vertices.size());
		auto* registry = MeshVaoRegistry::instance();
		// What other tests left let go of given back first, and no change of theirs left to make.
		registry->streamPlan({}, 0);
		settle();
		const auto [loadVertices, loadIndices] = MeshVaoRegistry::roomAtLoad(mesh);
		EXPECT_EQ(loadVertices, order.prefix[count - 1]);
		EXPECT_EQ(loadIndices, levels.back()->size());
		const auto before = registry->streamStatus();
		registry->initMeshes({ &mesh });
		// The buffers made larger for it drawn from once the frame has moved what they held.
		frame();
		const RenderMeshData data = registry->get(&mesh);
		ASSERT_NE(data.meshId, 0u);
		ASSERT_EQ(data.lodCount, count);
		const uint32_t id = data.meshId;
		const auto status = [&] { return registry->streamStatus(); };
		const auto vertexBytes = MeshVaoRegistry::kVertexBytes;
		const auto indexBytes = MeshVaoRegistry::kIndexBytes;
		const uint64_t root = loadVertices * vertexBytes + loadIndices * indexBytes;
		EXPECT_EQ(status().rootBytes - before.rootBytes, root);
		EXPECT_EQ(status().chains, before.chains + 1);

		// As the plan sees it: its coarsest, and what each finer level takes past it.
		{
			std::vector<uint32_t> ids;
			const auto chains = registry->streamChains(0.0, {}, ids);
			const auto at = std::find(ids.begin(), ids.end(), id);
			ASSERT_NE(at, ids.end());
			const auto& one = chains[static_cast<size_t>(at - ids.begin())];
			EXPECT_EQ(one.levels, count);
			EXPECT_EQ(one.root, root);
			EXPECT_EQ(one.held, count - 1);
			uint64_t indices = levels.back()->size();
			for (uint32_t level = count - 1; level-- > 0;) {
				indices += levels[level]->size();
				EXPECT_EQ(one.root + one.bytes[level], order.prefix[level] * vertexBytes + indices * indexBytes) << "level " << level;
			}
		}

		// The indices of a piece held from `level` on.
		const auto pieceIndices = [&](const uint32_t level) {
			uint64_t sum = 0;
			for (uint32_t l = level; l < count; ++l) {
				sum += levels[l]->size();
			}
			return sum;
		};
		const auto expectHeld = [&](const uint32_t held, const char* when) {
			const auto table = registry->meshTable(id, count);
			ASSERT_EQ(table.size(), count);
			for (uint32_t level = 0; level < count; ++level) {
				const auto& entry = table[level];
				EXPECT_EQ(entry.lodHeld, held) << when << ", level " << level;
				EXPECT_EQ(entry.lodIndex, level);
				EXPECT_EQ(entry.indexCount, levels[level]->size()) << "its own, whatever is held";
				EXPECT_EQ(entry.vertexCount, order.prefix[level]);
				if (held < count) {
					EXPECT_EQ(entry.firstVertex, table[held].firstVertex) << when << ", level " << level << ": one piece";
				}
				if (held <= level && level + 1 < count) {
					EXPECT_EQ(entry.firstIndex, table[level + 1].firstIndex + table[level + 1].indexCount) << when << ", level " << level;
				}
				else if (level < held && held < count) {
					EXPECT_EQ(entry.firstIndex, table[held].firstIndex) << when << ", level " << level << ": where the finest held is";
				}
			}
			expectReads(*kept.rhi, mesh, id, when);
			const auto now = status();
			const uint64_t piece = held < count ? order.prefix[held] * vertexBytes + pieceIndices(held) * indexBytes : 0;
			EXPECT_EQ(now.rootBytes + now.streamedBytes - before.rootBytes - before.streamedBytes, piece) << when;
		};
		expectHeld(count - 1, "put up");
		EXPECT_EQ(registry->meshTable(id, 1)[0].firstVertex, data.firstVertex) << "its coarsest where it was put up";
		// Its entries on the device as they are here, sent up with the frame's table.
		const auto sentAsTheyAre = [&] {
			Render::BufferHandle table;
			Render::DeviceThread::run([&] { table = registry->sendTable(); }, "Mesh streaming test");
			const auto sent = readBack<GpuMesh>(*kept.rhi, table, id, count);
			const auto now = registry->meshTable(id, count);
			return sent.size() == now.size() && std::memcmp(sent.data(), now.data(), now.size() * sizeof(GpuMesh)) == 0;
		};
		EXPECT_TRUE(sentAsTheyAre());

		// Finest: made ready by a worker as the frame begins it, made on the next.
		registry->streamPlan({ { id, 0 } }, 0);
		EXPECT_EQ(registry->streamPending(), 1u);
		EXPECT_GT(frame(), 0u);
		EXPECT_EQ(registry->streamPending(), 1u) << "on its way";
		EXPECT_EQ(registry->meshTable(id, 1)[0].lodHeld, count - 1) << "not made yet";
		frame();
		EXPECT_EQ(registry->streamPending(), 0u);
		expectHeld(0, "finest");
		EXPECT_TRUE(sentAsTheyAre());
		EXPECT_FALSE(registry->holds(id, 0)) << "made with this frame: on the device from the next";
		frame();
		EXPECT_TRUE(registry->holds(id, 0));

		// Coarser, to the finest level short of the coarsest: the piece's end let go of, given back once the frames in flight
		// (two) and the one sent up after it are done -- on the fourth after.
		const uint32_t coarse = count - 2;
		const auto retiredBefore = status().retiredBytes;
		registry->streamPlan({ { id, coarse } }, 1);
		EXPECT_EQ(registry->streamPending(), 0u) << "a level let go of waits for nothing";
		frame();
		expectHeld(coarse, "coarser");
		const uint64_t tail = (order.prefix[0] - order.prefix[coarse]) * vertexBytes + (pieceIndices(0) - pieceIndices(coarse)) * indexBytes;
		EXPECT_EQ(status().retiredBytes - retiredBefore, tail);
		for (int i = 0; i < 3; ++i) {
			frame();
		}
		EXPECT_EQ(status().retiredBytes - retiredBefore, tail);
		frame();
		EXPECT_EQ(status().retiredBytes, retiredBefore);

		// Held by what draws it by itself a level finer: made that fine, then no coarser whatever the plan asks, and finer as
		// it asks -- as the plan counts it (wantedLevel).
		{
			const uint32_t pin = coarse - 1;
			MeshStreaming::Held held({ { id, pin } });
			EXPECT_FALSE(held.ready());
			registry->streamPlan({ { id, pin } }, 0);
			frame();
			frame();
			expectHeld(pin, "pinned");
			EXPECT_FALSE(held.ready());
			frame();
			EXPECT_TRUE(held.ready());
			registry->streamPlan({ { id, count - 1 } }, 1);
			frame();
			expectHeld(pin, "pinned, asked coarser");
			registry->streamPlan({ { id, count } }, 1);
			frame();
			expectHeld(pin, "pinned, asked none");
			registry->streamPlan({ { id, 0 } }, 0);
			EXPECT_EQ(registry->streamPending(), 1u) << "pinned, asked finer: waits for it";
			frame();
			frame();
			EXPECT_EQ(registry->streamPending(), 0u);
			expectHeld(0, "pinned, asked finer");
			frame();
			EXPECT_TRUE(held.ready());
			registry->streamPlan({ { id, count } }, 1);
			frame();
			expectHeld(pin, "pinned, finer no more");
		}
		// None at all: its piece let go of, its entries pointing nowhere; and its coarsest back.
		registry->streamPlan({ { id, count } }, 1);
		frame();
		expectHeld(count, "none");
		EXPECT_EQ(status().bare, before.bare + 1);
		registry->streamPlan({ { id, count - 1 } }, 0);
		frame();
		frame();
		expectHeld(count - 1, "its coarsest again");
		settle();
		expectAccounted("after it");
		EXPECT_EQ(status().rootBytes, before.rootBytes + root);
		EXPECT_EQ(status().streamedBytes, before.streamedBytes);
	}

	// No more on its way at once than a frame may begin, one chain at least; the rest begin as those are made.
	TEST(MeshStreaming, PoolSendsAFramesWorthAtATime) {
		Kept kept;
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{});
		for (int i = 0; i < 4; ++i) {
			meshes.push_back(ball(20, 40));
			ASSERT_FALSE(meshes.back().lodIndices.empty());
		}
		auto* registry = MeshVaoRegistry::instance();
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : meshes) {
			pointers.push_back(&mesh);
		}
		registry->initMeshes(pointers);
		std::vector<std::pair<uint32_t, uint32_t>> changes;
		for (auto& mesh : meshes) {
			changes.emplace_back(registry->get(&mesh).meshId, 0);
		}
		registry->streamPlan(changes, 0);
		EXPECT_EQ(registry->streamPending(), 4u);
		EXPECT_GT(frame(1), 0u) << "one chain at least";
		EXPECT_EQ(registry->streamStatus().onTheirWay, 1u);
		EXPECT_EQ(registry->streamPending(), 4u) << "one on its way, three waiting";
		EXPECT_GT(frame(1), 0u) << "the next, once the first is made";
		EXPECT_EQ(registry->meshTable(changes[0].first, 1)[0].lodHeld, 0u);
		EXPECT_EQ(registry->streamPending(), 3u);
		frame();
		frame();
		EXPECT_EQ(registry->streamPending(), 0u);
		for (size_t i = 0; i < meshes.size(); ++i) {
			EXPECT_EQ(registry->meshTable(changes[i].first, 1)[0].lodHeld, 0u);
			expectReads(*kept.rhi, meshes[i], changes[i].first, "all made");
		}
		// Back to their coarsest, so the pool is as the other tests found it.
		for (size_t i = 0; i < changes.size(); ++i) {
			changes[i].second = static_cast<uint32_t>(meshes[i].lodIndices.size());
		}
		registry->streamPlan(changes, changes.size());
		settle();
	}

	// Two chains put up together lie back to back: the first made finer has no room at its end, so it goes where there is,
	// what it held moved there on the device, and its old place let go of; the second is left as it was.
	TEST(MeshStreaming, PoolMovesAPieceWithNoRoomAtItsEnd) {
		Kept kept;
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{ ball(24, 48), ball(24, 48) });
		auto* registry = MeshVaoRegistry::instance();
		registry->initMeshes({ &meshes[0], &meshes[1] });
		const auto first = registry->get(&meshes[0]);
		const auto second = registry->get(&meshes[1]);
		const auto [rootVertices, rootIndices] = MeshVaoRegistry::roomAtLoad(meshes[0]);
		ASSERT_EQ(second.firstVertex, first.firstVertex + rootVertices) << "back to back";
		ASSERT_EQ(second.firstIndex, first.firstIndex + rootIndices);
		const auto movedBefore = registry->streamStatus().movedBytes;
		registry->streamPlan({ { first.meshId, 0 } }, 0);
		frame();
		frame();
		const auto entry = registry->meshEntry(first.meshId);
		ASSERT_EQ(entry.lodHeld, 0u);
		EXPECT_NE(entry.firstVertex, first.firstVertex) << "moved";
		EXPECT_GE(registry->streamStatus().movedBytes - movedBefore,
			rootVertices * MeshVaoRegistry::kVertexBytes + rootIndices * MeshVaoRegistry::kIndexBytes) << "what it held moved on the device";
		expectReads(*kept.rhi, meshes[0], first.meshId, "moved");
		expectReads(*kept.rhi, meshes[1], second.meshId, "beside it");
		EXPECT_EQ(registry->meshEntry(second.meshId).firstVertex, second.firstVertex);
		registry->streamPlan({ { first.meshId, static_cast<uint32_t>(meshes[0].lodIndices.size()) } }, 1);
		settle();
		expectReads(*kept.rhi, meshes[0], first.meshId, "coarsest again");
		expectAccounted("after it");
	}

	// The buffers as large as the plan holds and an eighth more: made larger as the chains are made finer, everything kept
	// where it was; made smaller once the plan holds far less, the pieces at their end moved before it first; larger again
	// as the plan asks. Every chain reads as its mesh throughout.
	TEST(MeshStreaming, PoolFollowsWhatThePlanHolds) {
		Kept kept;
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{});
		for (int i = 0; i < 6; ++i) {
			meshes.push_back(ball(200, 400));
		}
		auto* registry = MeshVaoRegistry::instance();
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : meshes) {
			pointers.push_back(&mesh);
		}
		registry->initMeshes(pointers);
		std::vector<RenderMeshData> data;
		for (auto& mesh : meshes) {
			data.push_back(registry->get(&mesh));
			ASSERT_NE(data.back().meshId, 0u);
			ASSERT_GE(data.back().lodCount, 3u);
		}
		const auto askAll = [&](const bool finest) {
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			for (const auto& one : data) {
				changes.emplace_back(one.meshId, finest ? 0u : one.lodCount - 1);
			}
			registry->streamPlan(changes, finest ? 0 : changes.size());
			settle();
			// What was let go of given back, the pieces at the buffers' end moved before it and that given back too, and the
			// buffers made smaller.
			for (int i = 0; i < 12; ++i) {
				frame();
			}
			ASSERT_EQ(registry->streamPending(), 0u);
		};
		const auto readsAll = [&](const char* when) {
			for (size_t i = 0; i < meshes.size(); ++i) {
				expectReads(*kept.rhi, meshes[i], data[i].meshId, when);
			}
		};
		const auto fitsThePlan = [&](const char* when) {
			const auto status = registry->streamStatus();
			EXPECT_GE(status.capacityBytes, status.plannedBytes) << when;
			expectAccounted(when);
			return status;
		};

		const auto before = registry->streamStatus();
		askAll(true);
		const auto whole = fitsThePlan("held finest");
		EXPECT_GT(whole.resized, before.resized) << "made larger";
		readsAll("held finest");

		askAll(false);
		const auto coarse = fitsThePlan("held coarsest");
		EXPECT_GT(coarse.resized, whole.resized) << "made smaller";
		EXPECT_LT(coarse.capacityBytes, whole.capacityBytes / 2);
		readsAll("made smaller");

		askAll(true);
		fitsThePlan("finest again");
		readsAll("finest again");
		askAll(false);
	}

	// Chains of many sizes made finer, coarser and none at random, the frames' bytes few or many: after each round every
	// chain reads as its mesh at every level it holds, no two pieces share a unit, and every unit of the buffers is
	// accounted for once. Where the free ranges are many and short, stretches are made free by moving pieces.
	TEST(MeshStreaming, PoolStaysWholeUnderStress) {
		Kept kept;
		std::mt19937 random(23);
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{});
		// Together at their finest past the buffers' first size, so they are made larger, and of sizes far apart, so the free
		// ranges a large one finds are short.
		for (int i = 0; i < 40; ++i) {
			const int rings = 16 + static_cast<int>(random() % 72);
			meshes.push_back(ball(rings, 2 * rings));
		}
		auto* registry = MeshVaoRegistry::instance();
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : meshes) {
			pointers.push_back(&mesh);
		}
		registry->initMeshes(pointers);
		std::vector<uint32_t> ids;
		std::vector<uint32_t> counts;
		for (auto& mesh : meshes) {
			ids.push_back(registry->get(&mesh).meshId);
			counts.push_back(static_cast<uint32_t>(mesh.lodIndices.size()) + 1);
		}
		const auto before = registry->streamStatus();
		for (int round = 0; round < 40; ++round) {
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			size_t drops = 0;
			for (size_t i = 0; i < meshes.size(); ++i) {
				if (random() % 2 == 0) {
					const uint32_t level = random() % (counts[i] + 1);
					changes.emplace_back(ids[i], level);
				}
			}
			// Coarser first, as a plan orders them.
			std::stable_sort(changes.begin(), changes.end(), [&](const auto& a, const auto& b) {
				const uint32_t heldA = registry->meshEntry(a.first).lodHeld;
				const uint32_t heldB = registry->meshEntry(b.first).lodHeld;
				return (a.second > heldA) > (b.second > heldB);
			});
			for (const auto& [id, level] : changes) {
				drops += level > registry->meshEntry(id).lodHeld ? 1 : 0;
			}
			registry->streamPlan(changes, drops);
			const uint64_t bytes = random() % 2 == 0 ? (1u << 16) : UINT64_MAX;
			for (int i = 0; i < 64 && registry->streamPending() > 0; ++i) {
				frame(bytes);
			}
			ASSERT_EQ(registry->streamPending(), 0u) << "round " << round;
			std::vector<std::pair<uint64_t, uint64_t>> vertexRanges;
			std::vector<std::pair<uint64_t, uint64_t>> indexRanges;
			for (size_t i = 0; i < meshes.size(); ++i) {
				expectReads(*kept.rhi, meshes[i], ids[i], "stress");
				if (HasFatalFailure()) {
					FAIL() << "round " << round << ", chain " << i;
				}
				const auto table = registry->meshTable(ids[i], counts[i]);
				const uint32_t held = table[0].lodHeld;
				if (held < counts[i]) {
					vertexRanges.emplace_back(table[held].firstVertex, table[held].firstVertex + table[held].vertexCount);
					const auto& coarsest = table[counts[i] - 1];
					indexRanges.emplace_back(coarsest.firstIndex, table[held].firstIndex + table[held].indexCount);
				}
			}
			for (auto* ranges : { &vertexRanges, &indexRanges }) {
				std::sort(ranges->begin(), ranges->end());
				for (size_t k = 1; k < ranges->size(); ++k) {
					ASSERT_LE((*ranges)[k - 1].second, (*ranges)[k].first) << "round " << round << ": two pieces share a unit";
				}
			}
			for (int i = 0; i < 4; ++i) {
				frame();
			}
			expectAccounted("stress");
		}
		const auto after = registry->streamStatus();
		std::printf("  stretches made free %llu, buffers resized %llu, moved %.1f MiB\n",
			static_cast<unsigned long long>(after.clearings - before.clearings), static_cast<unsigned long long>(after.resized - before.resized),
			static_cast<double>(after.movedBytes - before.movedBytes) / (1024.0 * 1024.0));
		// Made larger and smaller: PoolFollowsWhatThePlanHolds.
		EXPECT_GT(after.clearings, before.clearings) << "no stretch made free: the test does not reach it";
		std::vector<std::pair<uint32_t, uint32_t>> back;
		for (size_t i = 0; i < meshes.size(); ++i) {
			back.emplace_back(ids[i], counts[i] - 1);
		}
		registry->streamPlan(back, 0);
		settle();
		for (size_t i = 0; i < meshes.size(); ++i) {
			expectReads(*kept.rhi, meshes[i], ids[i], "coarsest again");
		}
	}

	// Plans of chains made finer and coarser at random handed a budget: after each the buffers together are inside it
	// wherever what the plan holds, with the eighth they keep free, is -- made larger past it only for what it holds, and
	// smaller back once it fits again --, and every chain reads as its mesh.
	TEST(MeshStreaming, PoolStaysInsideTheBudget) {
		Kept kept;
		std::mt19937 random(41);
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{});
		// Together at their finest well past the buffers' first size and the budget.
		for (int i = 0; i < 24; ++i) {
			const int rings = 60 + static_cast<int>(random() % 100);
			meshes.push_back(ball(rings, 2 * rings));
		}
		auto* registry = MeshVaoRegistry::instance();
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : meshes) {
			pointers.push_back(&mesh);
		}
		registry->initMeshes(pointers);
		std::vector<uint32_t> ids;
		std::vector<uint32_t> counts;
		for (auto& mesh : meshes) {
			ids.push_back(registry->get(&mesh).meshId);
			counts.push_back(static_cast<uint32_t>(mesh.lodIndices.size()) + 1);
		}
		constexpr uint64_t kBudget = 32ull << 20;
		size_t inside = 0;
		size_t past = 0;
		for (int round = 0; round < 24; ++round) {
			// By turns the finest two levels, past the budget together, and the coarsest two, well inside it.
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			for (size_t i = 0; i < meshes.size(); ++i) {
				const uint32_t one = random() % 2;
				changes.emplace_back(ids[i], round % 2 == 0 ? one : counts[i] - 2 + one);
			}
			std::stable_sort(changes.begin(), changes.end(), [&](const auto& a, const auto& b) {
				return (a.second > registry->meshEntry(a.first).lodHeld) > (b.second > registry->meshEntry(b.first).lodHeld);
			});
			size_t drops = 0;
			for (const auto& [id, level] : changes) {
				drops += level > registry->meshEntry(id).lodHeld ? 1 : 0;
			}
			registry->streamPlan(changes, drops, kBudget);
			settle();
			for (int i = 0; i < 8; ++i) {
				frame();
			}
			ASSERT_EQ(registry->streamPending(), 0u) << "round " << round;
			for (size_t i = 0; i < meshes.size(); ++i) {
				expectReads(*kept.rhi, meshes[i], ids[i], "budget");
				if (HasFatalFailure()) {
					FAIL() << "round " << round << ", chain " << i;
				}
			}
			const auto status = registry->streamStatus();
			expectAccounted("budget");
			EXPECT_GE(status.capacityBytes, status.plannedBytes) << "round " << round;
			if (status.plannedBytes + status.plannedBytes / 8 <= kBudget) {
				EXPECT_LE(status.capacityBytes, kBudget) << "round " << round << ": the plan holds " << status.plannedBytes;
				++inside;
			}
			else {
				++past;
			}
		}
		std::printf("  plans inside the budget %zu, past it %zu, buffers resized %llu\n", inside, past,
			static_cast<unsigned long long>(registry->streamStatus().resized));
		EXPECT_GT(inside, 0u) << "no plan fit: the test does not reach the bound";
		EXPECT_GT(past, 0u) << "every plan fit: the test does not reach the buffers made larger past it";
		std::vector<std::pair<uint32_t, uint32_t>> back;
		for (size_t i = 0; i < meshes.size(); ++i) {
			back.emplace_back(ids[i], counts[i] - 1);
		}
		// No budget again for the tests after it.
		registry->streamPlan(back, back.size());
		settle();
	}

	// Models put up together, the meshes held whole taken first and the chains' roots after: where the roots make the
	// buffers larger, they are made larger while the whole meshes' room is taken and not yet written -- it stays where it
	// is, and what the old buffers held there is not copied over what is written into it.
	TEST(MeshStreaming, PoolKeepsWhatItPutsUpWhileItIsLaidAgain) {
		Kept kept;
		auto* registry = MeshVaoRegistry::instance();
		settle();
		auto& wholes = lasting(std::vector<Mesh<Vertex3D>>{});
		size_t wholeVertices = 0;
		size_t wholeIndices = 0;
		for (int i = 0; i < 3; ++i) {
			wholes.push_back(wholeBall(20 + 4 * i));
			wholeVertices += wholes.back().vertices.size();
			wholeIndices += wholes.back().indices.size();
		}
		// Room for the whole ones as it is, so it is the roots that make the buffers larger.
		registry->reserve(wholeVertices, wholeIndices);
		auto& chains = lasting(pastTheFreeRoom());
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : wholes) {
			pointers.push_back(&mesh);
		}
		for (auto& mesh : chains) {
			pointers.push_back(&mesh);
		}
		const auto before = registry->streamStatus();
		registry->initMeshes(pointers);
		frame();
		EXPECT_GT(registry->streamStatus().resized, before.resized) << "the roots did not make the buffers larger: the test does not reach it";
		for (auto& mesh : wholes) {
			const auto& data = registry->get(&mesh);
			ASSERT_NE(data.meshId, 0u);
			expectWholeReads(*kept.rhi, mesh, registry->meshEntry(data.meshId), registry->vertexBuffers(), registry->indexBuffer(), "put up whole");
		}
		for (auto& mesh : chains) {
			expectReads(*kept.rhi, mesh, registry->get(&mesh).meshId, "a root put up");
		}
	}

	// The frame's table sent up, then the buffers made larger before its list is begun (a model put up while the device's
	// thread waits): the frame draws from the buffers its table points into, each entry as it went up; the move and the new
	// entries are the next frame's, and read as the meshes once it is recorded.
	TEST(MeshStreaming, PoolDrawsAFrameAsItsTableWentUp) {
		Kept kept;
		auto* registry = MeshVaoRegistry::instance();
		settle();
		auto& held = lasting(heavyRoot(30));
		auto& whole = lasting(wholeBall(16));
		registry->initMeshes({ &held, &whole });
		settle();
		const uint32_t heldId = registry->get(&held).meshId;
		const uint32_t wholeId = registry->get(&whole).meshId;
		auto& chains = lasting(pastTheFreeRoom());
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : chains) {
			pointers.push_back(&mesh);
		}
		std::array<Render::BufferHandle, VertexStreams::kCount> bound{};
		Render::BufferHandle boundIndices;
		GpuMesh heldBefore{};
		Render::DeviceThread::run([&] {
			registry->sendTable();
			bound = registry->vertexBuffers();
			boundIndices = registry->indexBuffer();
			heldBefore = registry->meshEntry(heldId);
			const auto resized = registry->streamStatus().resized;
			registry->initMeshes(pointers);
			EXPECT_GT(registry->streamStatus().resized, resized) << "not made larger: the test does not reach it";
		}, "Mesh streaming test");
		// Drawn in the frame: the buffers and the entries its table had.
		EXPECT_EQ(registry->vertexBuffers(), bound);
		EXPECT_EQ(registry->indexBuffer(), boundIndices);
		const auto drawn = registry->drawnEntry(heldId);
		EXPECT_EQ(drawn.firstVertex, heldBefore.firstVertex);
		EXPECT_EQ(drawn.firstIndex, heldBefore.firstIndex);
		EXPECT_EQ(registry->drawnEntry(registry->get(&chains.front()).meshId).indexCount, 0u) << "a mesh put up after the table is drawn";
		expectWholeReads(*kept.rhi, whole, registry->drawnEntry(wholeId), bound, boundIndices, "the frame's whole mesh");
		{
			// The held chain's coarsest, read from the frame's buffers where its drawn entry says.
			const auto coarsest = registry->drawnEntry(heldId + 1);
			const auto places = readBack<VertexStreams::Place>(*kept.rhi, bound[VertexStreams::kPlace], coarsest.firstVertex, coarsest.vertexCount);
			const auto indices = readBack<uint32_t>(*kept.rhi, boundIndices, coarsest.firstIndex, coarsest.indexCount);
			ASSERT_EQ(indices.size(), held.lodIndices[0].size());
			for (size_t i = 0; i < indices.size(); ++i) {
				ASSERT_LT(indices[i], places.size());
				ASSERT_EQ(places[indices[i]].position[1], held.vertices.read()[held.lodIndices[0][i]].position.y) << "index " << i;
			}
		}
		// Its list, then the next frame's: the move recorded, the new entries read as the meshes.
		frame();
		frame();
		EXPECT_NE(registry->vertexBuffers(), bound);
		expectReads(*kept.rhi, held, heldId, "after the move");
		expectWholeReads(*kept.rhi, whole, registry->meshEntry(wholeId), registry->vertexBuffers(), registry->indexBuffer(), "after the move");
		for (auto& mesh : chains) {
			expectReads(*kept.rhi, mesh, registry->get(&mesh).meshId, "put up during the frame");
		}
	}

	namespace {
		// A frame of a pool of the test's own on the device's thread, driven by hand as MeshVaoRegistry drives its own: what
		// no frame in flight reads given back and a remake a worker is done with put in place, the growths of `made` made, the
		// frame's end, its buffers taken and its moves recorded.
		void poolFrame(MeshPool& pool, const std::vector<uint32_t>& made = {}) {
			Render::DeviceThread::run([&] {
				pool.begin(2);
				for (const uint32_t id : made) {
					pool.made(id);
				}
				pool.end();
				pool.seal();
				std::vector<MeshPool::Move> moves;
				std::vector<Render::BufferHandle> left;
				pool.takeMoves(moves, left);
				auto* rhi = Engine::instance()->rhi();
				const auto cmd = rhi->beginCommandList(Render::CommandListType::Graphics);
				pool.recordMoves(cmd, moves, std::move(left));
				rhi->endCommandList(cmd);
			}, "Mesh pool test");
		}

		// What a piece of the test's pool holds: its vertices at (its id, their place in it), its indices its id's millions
		// and their place.
		std::vector<Vertex3D> poolVertices(const uint32_t id, const uint32_t from, const uint32_t to) {
			std::vector<Vertex3D> out(to - from);
			for (uint32_t k = from; k < to; ++k) {
				out[k - from].position = { static_cast<float>(id), static_cast<float>(k), 0.f };
			}
			return out;
		}
		std::vector<uint32_t> poolIndices(const uint32_t id, const uint32_t from, const uint32_t to) {
			std::vector<uint32_t> out(to - from);
			for (uint32_t k = from; k < to; ++k) {
				out[k - from] = id * 1000000u + k;
			}
			return out;
		}
		// What a growth of piece `id` adds, written by hand where it lies as a worker writes it.
		void writePoolGrowth(MeshPool& pool, const uint32_t id) {
			auto& growth = *pool.piece(id).growth;
			const auto vertices = poolVertices(id, growth.from.vertices, growth.to.vertices);
			const auto indices = poolIndices(id, growth.from.indices, growth.to.indices);
			pool.writeGrowth(growth, vertices.data(), vertices.size(), indices.data(), indices.size());
		}
		// `units` of what was written for `id`, read from `at` in the frame's buffers.
		void expectPoolReads(Render::NullRHI& rhi, const MeshPool& pool, const uint32_t id, const MeshPool::Place at, const MeshPool::Units units,
			const char* when) {
			const auto places = readBack<VertexStreams::Place>(rhi, pool.boundStreams()[VertexStreams::kPlace], at.vertex, units.vertices);
			const auto indices = readBack<uint32_t>(rhi, pool.boundIndices(), at.index, units.indices);
			ASSERT_EQ(places.size(), units.vertices) << when << ", " << id;
			ASSERT_EQ(indices.size(), units.indices) << when << ", " << id;
			for (uint32_t k = 0; k < units.vertices; ++k) {
				ASSERT_EQ(places[k].position[0], static_cast<float>(id)) << when << ", " << id << ", vertex " << k;
				ASSERT_EQ(places[k].position[1], static_cast<float>(k)) << when << ", " << id << ", vertex " << k;
			}
			for (uint32_t k = 0; k < units.indices; ++k) {
				ASSERT_EQ(indices[k], id * 1000000u + k) << when << ", " << id << ", index " << k;
			}
		}
	}

	// A pool laid again by its worker while it is used (MeshPool, one of the test's own, driven by hand): what the growths on
	// their way write -- before it is asked, while it is worked out, after it is put in place -- lies where their pieces are
	// laid; no growth begins meanwhile; what is put up meanwhile waits for it to be put in place and is laid after it; the
	// owner's part worked out from where the pieces lie then. Made larger with growths on their way, what one wrote is copied
	// with the rest and the other writes into the new buffers. Every piece reads as what was written into it.
	TEST(MeshStreaming, PoolLaidAgainKeepsWhatChangesMeanwhile) {
		Kept kept;
		ASSERT_NE(kept.rhi, nullptr);
		struct Told : MeshPool::Owner {
			int prepared = 0;
			int puts = 0;
			std::vector<MeshPool::Place> places;
			void prepare(const MeshPool::Remake& remake) override {
				++prepared;
				places = remake.places;
			}
			void put(const MeshPool::Remake&) override {
				++puts;
			}
		} owner;
		const VertexStreams::SkinList skins;
		MeshPool pool(&owner, skins);
		// However the test ends, no worker reads the pool once it is gone.
		struct Settled {
			MeshPool& pool;
			~Settled() {
				if (const auto remake = pool.remaking()) {
					pool.waitFor(*remake);
				}
			}
		} settled{ pool };
		// Far longer than what it holds, so the plan lays it again smaller.
		Render::DeviceThread::run([&] { pool.reserve({ 600000, 2200000 }); }, "Mesh pool test");
		constexpr uint32_t kPieces = 8;
		std::vector<MeshPool::Units> units;
		MeshPool::Units all;
		for (uint32_t i = 0; i < kPieces; ++i) {
			units.push_back({ 1000 + 300 * i, 3000 + 600 * i });
			all.vertices += units.back().vertices;
			all.indices += units.back().indices;
		}
		// Put up back to back, as roots are.
		Render::DeviceThread::run([&] {
			MeshPool::Place at;
			ASSERT_TRUE(pool.takeRoots(all, at));
			for (uint32_t i = 0; i < kPieces; ++i) {
				ASSERT_EQ(pool.addPiece(at, units[i]), i);
				const auto vertices = poolVertices(i, 0, units[i].vertices);
				const auto indices = poolIndices(i, 0, units[i].indices);
				pool.write(at, vertices.data(), vertices.size(), indices.data(), indices.size());
				at.vertex += units[i].vertices;
				at.index += units[i].indices;
			}
		}, "Mesh pool test");
		poolFrame(pool);
		const auto expectPieces = [&](const char* when) {
			for (uint32_t id = 0; id < kPieces; ++id) {
				expectPoolReads(*kept.rhi, pool, id, pool.piece(id).at, pool.piece(id).held, when);
				if (::testing::Test::HasFatalFailure()) {
					return;
				}
			}
		};
		expectPieces("put up");
		const auto before = pool.status();

		// Three pieces made to hold three times as much: each one's end is the next one's, so it is moved.
		const auto thrice = [&](const uint32_t id) { return MeshPool::Units{ units[id].vertices * 3, units[id].indices * 3 }; };
		for (const uint32_t id : { 0u, 2u, 4u }) {
			ASSERT_EQ(pool.grow(id, thrice(id)), MeshPool::Room::Taken);
		}
		ASSERT_TRUE(pool.piece(0).growth->moves[0]) << "its end is the next piece's: moved";
		writePoolGrowth(pool, 0);
		// And one made to hold half: its end let go of, read by the frames in flight.
		pool.cut(6, { units[6].vertices / 2, units[6].indices / 2 });
		// A plan of far less than its room: laid again smaller, by a worker.
		std::array<uint64_t, 2> planned{};
		for (uint32_t i = 0; i < kPieces; ++i) {
			planned[0] += thrice(i).vertices;
			planned[1] += thrice(i).indices;
		}
		pool.plan(planned, UINT64_MAX);
		pool.end();
		ASSERT_TRUE(pool.laying()) << "not laid again smaller: the test does not reach it";
		EXPECT_EQ(pool.grow(1, thrice(1)), MeshPool::Room::Wait) << "a growth begun while it is laid again";
		writePoolGrowth(pool, 2);
		// What is put up meanwhile: the laying put in place first, its room taken after.
		const MeshPool::Units wholeUnits{ 500, 1500 };
		MeshPool::Place wholeAt;
		Render::DeviceThread::run([&] {
			ASSERT_TRUE(pool.takeWhole(wholeUnits, wholeAt, false));
			EXPECT_FALSE(pool.laying());
			const auto vertices = poolVertices(kPieces, 0, wholeUnits.vertices);
			const auto indices = poolIndices(kPieces, 0, wholeUnits.indices);
			pool.write(wholeAt, vertices.data(), vertices.size(), indices.data(), indices.size());
		}, "Mesh pool test");
		EXPECT_EQ(owner.prepared, 1);
		EXPECT_EQ(owner.puts, 1);
		ASSERT_EQ(owner.places.size(), kPieces);
		for (uint32_t id = 0; id < kPieces; ++id) {
			EXPECT_EQ(owner.places[id].vertex, pool.piece(id).at.vertex) << "piece " << id << ": worked out where it is laid";
			EXPECT_EQ(owner.places[id].index, pool.piece(id).at.index) << "piece " << id;
		}
		EXPECT_LT(pool.status().capacityBytes, before.capacityBytes) << "laid again smaller";
		writePoolGrowth(pool, 4);
		// The three made on the next frame, each written before, while or after the pool was laid again.
		poolFrame(pool, { 0, 2, 4 });
		expectPieces("laid again");
		expectPoolReads(*kept.rhi, pool, kPieces, wholeAt, wholeUnits, "put up while laid again");

		// Made larger, at once, with two growths on their way: one written before, one after.
		ASSERT_EQ(pool.grow(1, thrice(1)), MeshPool::Room::Taken);
		ASSERT_EQ(pool.grow(3, thrice(3)), MeshPool::Room::Taken);
		writePoolGrowth(pool, 1);
		const auto resized = pool.status().resized;
		const auto vertexBuffer = pool.boundStreams()[VertexStreams::kPlace];
		Render::DeviceThread::run([&] { pool.reserve({ 2000000, 0 }); }, "Mesh pool test");
		EXPECT_GT(pool.status().resized, resized) << "not made larger: the test does not reach it";
		writePoolGrowth(pool, 3);
		poolFrame(pool, { 1, 3 });
		EXPECT_NE(pool.boundStreams()[VertexStreams::kPlace], vertexBuffer);
		expectPieces("made larger");
		expectPoolReads(*kept.rhi, pool, kPieces, wholeAt, wholeUnits, "made larger");

		// Its buffers let go of: what was let go of given back and the pool laid again smaller by it put in place, the old
		// buffers let go of by the frames after, the last here.
		for (int i = 0; i < 12 && (i < 6 || pool.remaking()); ++i) {
			if (const auto remake = pool.remaking()) {
				pool.waitFor(*remake);
			}
			poolFrame(pool);
		}
		ASSERT_FALSE(pool.remaking());
		poolFrame(pool);
		expectPieces("at the end");
		auto* rhi = Engine::instance()->rhi();
		for (const auto buffer : pool.boundStreams()) {
			rhi->destroyBuffer(buffer);
		}
		rhi->destroyBuffer(pool.boundIndices());
	}

	// The frame's table sent up, then the pool laid again by its worker put in place before the frame's list is begun (a
	// model put up while the device's thread waits): the frame draws from the buffers its table points into, each entry as
	// it went up, its table on the device as it was; the table laid again with the pool, made by the same worker, is the
	// next frame's, and every chain reads as its mesh once the move is recorded.
	TEST(MeshStreaming, PoolDrawsAFrameAsItsTableWentUpWhileLaidAgain) {
		Kept kept;
		auto* registry = MeshVaoRegistry::instance();
		settle();
		auto& meshes = lasting(std::vector<Mesh<Vertex3D>>{});
		for (int i = 0; i < 6; ++i) {
			meshes.push_back(ball(200, 400));
		}
		std::vector<Mesh<Vertex3D>*> pointers;
		for (auto& mesh : meshes) {
			pointers.push_back(&mesh);
		}
		registry->initMeshes(pointers);
		std::vector<RenderMeshData> data;
		for (auto& mesh : meshes) {
			data.push_back(registry->get(&mesh));
			ASSERT_NE(data.back().meshId, 0u);
		}
		const auto askAll = [&](const bool finest) {
			std::vector<std::pair<uint32_t, uint32_t>> changes;
			for (const auto& one : data) {
				changes.emplace_back(one.meshId, finest ? 0u : one.lodCount - 1);
			}
			registry->streamPlan(changes, finest ? 0 : changes.size());
		};
		// Finest, then coarsest: once what was let go of is given back, the pool is laid again smaller.
		askAll(true);
		settle();
		askAll(false);
		bool laying = false;
		for (int i = 0; i < 16 && !laying; ++i) {
			frame();
			laying = registry->streamStatus().remaking;
		}
		ASSERT_TRUE(laying) << "not laid again: the test does not reach it";

		auto& extra = lasting(ball(30, 60));
		std::array<Render::BufferHandle, VertexStreams::kCount> bound{};
		Render::BufferHandle boundIndices;
		Render::BufferHandle table;
		std::vector<std::vector<GpuMesh>> sent;
		Render::DeviceThread::run([&] {
			table = registry->sendTable();
			bound = registry->vertexBuffers();
			boundIndices = registry->indexBuffer();
			for (const auto& one : data) {
				sent.push_back(registry->meshTable(one.meshId, one.lodCount));
			}
			const auto resized = registry->streamStatus().resized;
			registry->initMeshes({ &extra });
			EXPECT_GT(registry->streamStatus().resized, resized) << "the pool laid again not put in place";
		}, "Mesh streaming test");
		EXPECT_FALSE(registry->streamStatus().remaking);
		// Drawn in the frame: its buffers, its entries, its table on the device.
		EXPECT_EQ(registry->vertexBuffers(), bound);
		EXPECT_EQ(registry->indexBuffer(), boundIndices);
		bool moved = false;
		for (size_t i = 0; i < data.size(); ++i) {
			std::vector<GpuMesh> drawn;
			for (uint32_t level = 0; level < data[i].lodCount; ++level) {
				drawn.push_back(registry->drawnEntry(data[i].meshId + level));
				const auto now = registry->meshEntry(data[i].meshId + level);
				moved = moved || now.firstVertex != drawn.back().firstVertex || now.firstIndex != drawn.back().firstIndex;
			}
			EXPECT_EQ(std::memcmp(drawn.data(), sent[i].data(), drawn.size() * sizeof(GpuMesh)), 0) << "chain " << i << ": drawn as it went up";
			const auto onDevice = readBack<GpuMesh>(*kept.rhi, table, data[i].meshId, data[i].lodCount);
			ASSERT_EQ(onDevice.size(), sent[i].size());
			EXPECT_EQ(std::memcmp(onDevice.data(), sent[i].data(), onDevice.size() * sizeof(GpuMesh)), 0) << "chain " << i << ": the frame's table";
			expectReadsFrom(*kept.rhi, meshes[i], drawn, bound, boundIndices, "the frame's");
		}
		EXPECT_TRUE(moved) << "no piece moved: not laid again";
		EXPECT_EQ(registry->drawnEntry(registry->get(&extra).meshId).indexCount, 0u) << "a mesh put up after the table is drawn";
		// Its list, then the next frame's: the move recorded, the table laid again on the device as it is here.
		frame();
		frame();
		EXPECT_NE(registry->vertexBuffers(), bound);
		for (size_t i = 0; i < meshes.size(); ++i) {
			expectReads(*kept.rhi, meshes[i], data[i].meshId, "laid again");
		}
		expectReads(*kept.rhi, extra, registry->get(&extra).meshId, "put up as it was laid again");
		Render::BufferHandle now;
		Render::DeviceThread::run([&] { now = registry->sendTable(); }, "Mesh streaming test");
		const auto all = registry->meshTable();
		const auto onDevice = readBack<GpuMesh>(*kept.rhi, now, 0, all.size());
		ASSERT_EQ(onDevice.size(), all.size());
		EXPECT_EQ(std::memcmp(onDevice.data(), all.data(), all.size() * sizeof(GpuMesh)), 0) << "the table on the device as it is";
		settle();
		expectAccounted("after it");
	}

	// A pool at its budget's bound broken up into many short free ranges (every fourth piece let go of): a frame's growths
	// short of room in one range get a stretch cleared; growths asking more than it holds while it is on its way get the
	// pool laid again whole by its worker, the free room gathered at its end -- not a stretch every few frames, a few levels
	// each --, and then every one of them finds its room. Every piece reads as what was written into it.
	TEST(MeshStreaming, PoolBrokenUpIsLaidAgainWhole) {
		Kept kept;
		ASSERT_NE(kept.rhi, nullptr);
		struct Told : MeshPool::Owner {
			int prepared = 0;
			void prepare(const MeshPool::Remake&) override {
				++prepared;
			}
			void put(const MeshPool::Remake&) override {}
		} owner;
		const VertexStreams::SkinList skins;
		MeshPool pool(&owner, skins);
		struct Settled {
			MeshPool& pool;
			~Settled() {
				if (const auto remake = pool.remaking()) {
					pool.waitFor(*remake);
				}
			}
		} settled{ pool };
		// The buffers filled by pieces back to back, and the room left after them by one more.
		constexpr uint32_t kPieces = 1024;
		const MeshPool::Units one{ 256, 1024 };
		Render::DeviceThread::run([&] {
			MeshPool::Place at;
			ASSERT_TRUE(pool.takeRoots({ one.vertices * kPieces, one.indices * kPieces }, at));
			for (uint32_t i = 0; i < kPieces; ++i) {
				ASSERT_EQ(pool.addPiece(at, one), i);
				const auto vertices = poolVertices(i, 0, one.vertices);
				const auto indices = poolIndices(i, 0, one.indices);
				pool.write(at, vertices.data(), vertices.size(), indices.data(), indices.size());
				at.vertex += one.vertices;
				at.index += one.indices;
			}
			const MeshPool::Units rest{ static_cast<uint32_t>(pool.free(0).free()), static_cast<uint32_t>(pool.free(1).free()) };
			ASSERT_LE(pool.free(0).pieces(), 1u);
			ASSERT_LE(pool.free(1).pieces(), 1u);
			ASSERT_TRUE(pool.takeRoots(rest, at));
			ASSERT_EQ(pool.addPiece(at, rest), kPieces);
			const auto vertices = poolVertices(kPieces, 0, rest.vertices);
			const auto indices = poolIndices(kPieces, 0, rest.indices);
			pool.write(at, vertices.data(), vertices.size(), indices.data(), indices.size());
		}, "Mesh pool test");
		ASSERT_EQ(pool.status().freeBytes, 0u) << "not filled: the test does not reach the bound";
		// Every fourth piece let go of: as many short free ranges once they are given back, each as long as a piece.
		for (uint32_t i = 0; i < kPieces; i += 4) {
			pool.cut(i, {});
		}
		for (int i = 0; i < 5; ++i) {
			poolFrame(pool);
		}
		ASSERT_EQ(pool.status().freePieces, kPieces / 2) << "the free room not broken up";
		// At its budget's bound: what it holds is all it may.
		std::array<uint64_t, 2> held{};
		for (uint32_t i = 0; i <= kPieces; ++i) {
			held[0] += pool.piece(i).held.vertices;
			held[1] += pool.piece(i).held.indices;
		}
		pool.plan(held, pool.status().capacityBytes);
		// Sixteen pieces between two held asked to hold twice as much -- none can grow where it ends, none fits in a free
		// range --, eight a frame, each asking again till it is taken, as the registry asks.
		const MeshPool::Units twice{ one.vertices * 2, one.indices * 2 };
		std::vector<uint32_t> asking;
		std::vector<uint32_t> taken;
		const auto ask = [&] {
			std::vector<uint32_t> still;
			for (const uint32_t id : asking) {
				if (pool.grow(id, twice) == MeshPool::Room::Taken) {
					writePoolGrowth(pool, id);
					taken.push_back(id);
				}
				else {
					still.push_back(id);
				}
			}
			asking = std::move(still);
		};
		const auto clearings = pool.status().clearings;
		bool laid = false;
		int underWay = 0; // the frames the laying has been worked out for
		for (int frame = 0; frame < 24 && (taken.size() < 16 || pool.remaking()); ++frame) {
			Render::DeviceThread::run([&] {
				pool.begin(2);
				if (frame < 2) {
					for (uint32_t k = 0; k < 8; ++k) {
						asking.push_back(2 + 4 * (8 * frame + k));
					}
				}
				if (!pool.laying()) {
					std::vector<uint32_t> made;
					made.swap(taken);
					for (const uint32_t id : made) {
						pool.made(id);
					}
					ask();
				}
				pool.end();
				laid = laid || pool.laying();
				pool.seal();
				std::vector<MeshPool::Move> moves;
				std::vector<Render::BufferHandle> left;
				pool.takeMoves(moves, left);
				auto* rhi = Engine::instance()->rhi();
				const auto cmd = rhi->beginCommandList(Render::CommandListType::Graphics);
				pool.recordMoves(cmd, moves, std::move(left));
				rhi->endCommandList(cmd);
			}, "Mesh pool test");
			// A worker works the laying out while the frames go on, and these take a fraction of a millisecond each: past a few
			// it is waited for, or a worker held up would find them all gone.
			const auto remake = pool.remaking();
			underWay = remake ? underWay + 1 : 0;
			if (underWay > 3) {
				pool.waitFor(*remake);
			}
		}
		EXPECT_GT(pool.status().clearings, clearings) << "no stretch cleared first";
		EXPECT_TRUE(laid) << "not laid again while a stretch was on its way";
		EXPECT_EQ(owner.prepared, 1) << "laid again more than once";
		EXPECT_TRUE(asking.empty()) << asking.size() << " growths never found room";
		// The last made, recorded.
		Render::DeviceThread::run([&] {
			for (const uint32_t id : taken) {
				pool.made(id);
			}
		}, "Mesh pool test");
		poolFrame(pool);
		poolFrame(pool);
		for (uint32_t id = 0; id <= kPieces; ++id) {
			expectPoolReads(*kept.rhi, pool, id, pool.piece(id).at, pool.piece(id).held, "laid again");
			if (::testing::Test::HasFatalFailure()) {
				return;
			}
		}
		for (int i = 0; i < 6; ++i) {
			poolFrame(pool);
		}
		auto* rhi = Engine::instance()->rhi();
		for (const auto buffer : pool.boundStreams()) {
			rhi->destroyBuffer(buffer);
		}
		rhi->destroyBuffer(pool.boundIndices());
	}

	// A mesh's vertices given anew (reshape) are what is read of it from the next frame, whether it is held whole or as a chain,
	// at whichever level it holds then and at the finer ones it is given later; its entries tell its new box and how far its
	// levels stray, while the frame before is drawn by its own.
	TEST(MeshStreaming, AMeshReshapedIsReadAsItIsNow) {
		Kept kept;
		ASSERT_NE(kept.rhi, nullptr) << "the tests run on the None backend";
		auto& stream = Params::value("Geometry", "stream", true);
		const bool was = stream;
		const EngineTests::Finally putBack([&] { stream = was; });
		auto* registry = MeshVaoRegistry::instance();
		registry->streamPlan({}, 0);
		settle();
		stream = false;
		auto& whole = lasting(ball(16, 32));
		registry->initMeshes({ &whole });
		stream = true;
		auto& chain = lasting(ball(20, 40));
		registry->initMeshes({ &chain });
		frame();
		settle();
		const auto wholeId = registry->get(&whole).meshId;
		const auto chainId = registry->get(&chain).meshId;
		const auto levels = static_cast<uint32_t>(levelsOf(chain).size());
		ASSERT_GT(levels, 1u);
		// Each twice as tall as it is, and moved by `up`: a ball's top, at 3, at 9 and then at 18.
		const auto give = [&](Mesh<Vertex3D>& mesh, const float up) {
			auto copy = mesh.vertices;
			auto& vertices = copy.edit();
			for (auto& v : vertices) {
				v.position.y = v.position.y * 2.f + up;
			}
			registry->reshape(&mesh, std::move(vertices), std::vector<float>(mesh.lodErrors.size(), 0.5f));
		};
		// The frame's table sent, which makes what was given, and its list with the moves.
		const auto drawn = [&] {
			Render::DeviceThread::run([&] { registry->sendTable(); }, "Mesh streaming test");
			frame();
		};
		const auto expect = [&](const float top, const char* when) {
			const auto table = registry->meshTable(wholeId, 1);
			ASSERT_EQ(table.size(), 1u) << when;
			EXPECT_NEAR(table[0].boundsMax[1], top, 1e-4f) << when;
			expectWholeReads(*kept.rhi, whole, table[0], registry->vertexBuffers(), registry->indexBuffer(), when);
			expectReads(*kept.rhi, chain, chainId, when);
			for (const auto& entry : registry->meshTable(chainId, levels)) {
				EXPECT_NEAR(entry.boundsMax[1], top, 1e-4f) << when;
				EXPECT_EQ(entry.lodErrors[0], 0.5f) << when;
			}
		};
		give(whole, 3.f);
		give(chain, 3.f);
		drawn();
		expect(9.f, "reshaped at the coarsest");
		// Finer, of the vertices it has now.
		registry->streamPlan({ { chainId, 0u } }, 0);
		settle();
		ASSERT_EQ(registry->meshTable(chainId, 1)[0].lodHeld, 0u);
		expect(9.f, "made finer after");
		// Again, given twice before a frame: the last stands; and asked for coarser at once with it.
		give(whole, 100.f);
		give(chain, 100.f);
		give(whole, 0.f);
		give(chain, 0.f);
		registry->streamPlan({ { chainId, levels - 1 } }, 1);
		settle();
		drawn();
		expect(18.f, "reshaped again");
		// Not one whose vertices are not as many.
		registry->reshape(&chain, std::vector<Vertex3D>(3), {});
		drawn();
		expect(18.f, "given others");
	}

	// A mesh is made again on the device as it was laid, whatever Geometry/stream says by then: one laid whole while
	// streaming was off is written whole again once it is on, and a chain laid while it was on is written as the chain it
	// holds once it is off -- each read back where its entries say, as the device reads it.
	TEST(MeshStreaming, ADeviceMadeAnewWritesEachMeshAsItWasLaid) {
		Kept kept;
		ASSERT_NE(kept.rhi, nullptr) << "the tests run on the None backend";
		auto& stream = Params::value("Geometry", "stream", true);
		const bool was = stream;
		const EngineTests::Finally putBack([&] { stream = was; });
		auto* registry = MeshVaoRegistry::instance();
		registry->streamPlan({}, 0);
		settle();

		stream = false;
		auto& whole = lasting(ball(24, 48));
		registry->initMeshes({ &whole });
		frame();
		stream = true;
		auto& chain = lasting(ball(20, 40));
		registry->initMeshes({ &chain });
		frame();
		settle();
		const RenderMeshData wholeData = registry->get(&whole);
		const RenderMeshData chainData = registry->get(&chain);
		ASSERT_NE(wholeData.meshId, 0u);
		ASSERT_NE(chainData.meshId, 0u);
		const auto remake = [&](const bool on, const char* when) {
			stream = on;
			registry->letGoOfDevice();
			registry->makeOnDevice();
			frame();
			settle();
			const auto table = registry->meshTable(wholeData.meshId, 1);
			ASSERT_EQ(table.size(), 1u) << when;
			expectWholeReads(*kept.rhi, whole, table[0], registry->vertexBuffers(), registry->indexBuffer(), when);
			expectReads(*kept.rhi, chain, chainData.meshId, when);
		};
		remake(true, "made anew with streaming on");
		remake(false, "made anew with streaming off");
	}
}
