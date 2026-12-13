#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <random>
#include <set>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "assetsModule/modelModule/MeshStreamingPlan.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "core/Engine.h"
#include "renderModule/DeviceThread.h"

// Meshes' levels of detail streamed (MeshStreaming.h): the order a chain's vertices are laid in, the ranges of the shared
// buffers given out and taken back, the plan of which level each chain holds within a budget, and the pool as the device
// holds a chain through it.
namespace SFE::MeshStreamingTests {
	using MeshStreaming::Chain;
	using MeshStreaming::Fit;
	using MeshStreaming::FreeRanges;
	using MeshStreaming::kMostLevels;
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
		Mesh<Vertex3D> ball(const int rings, const int columns) {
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
					mesh.vertices.push_back(v);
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
			buildMeshLods(mesh);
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
		// finer than its coarsest.
		Chain chain(const uint32_t levels, const uint64_t perLevel, const float need, const float seen = 0.f, const uint32_t held = UINT32_MAX) {
			Chain one;
			one.levels = levels;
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
				bytes += one.bytes[(std::min)(one.held, one.levels - 1)];
			}
			return bytes;
		}

		void apply(std::vector<Chain>& chains, const MeshStreaming::Plan& made) {
			for (const auto& change : made.changes) {
				chains[change.chain].held = change.level;
			}
		}

		// A frame's changes made, on the device's thread as GpuScene::upload makes them, and its list begun with what was
		// laid again moved, as RenderSystem begins it: what it sent.
		uint64_t frame(const uint64_t bytes = UINT64_MAX) {
			uint64_t sent = 0;
			Render::DeviceThread::run([&] {
				auto* registry = MeshVaoRegistry::instance();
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
	// Ranges packed one after another keep every unit: a buffer moved by the runs holds at each range's new place what it
	// held at its old one, the ranges back to back from the start in the order they lay, neighbours moved as one run.
	TEST(MeshStreaming, PackMovesEveryRangeWhole) {
		std::mt19937 random(5);
		for (int round = 0; round < 50; ++round) {
			std::vector<uint64_t> at;
			std::vector<uint64_t> counts;
			uint64_t end = 0;
			for (int i = 0; i < 40; ++i) {
				// Gaps between some, none between others; some empty.
				end += random() % 3 == 0 ? 0 : random() % 20;
				const uint64_t count = random() % 5 == 0 ? 0 : 1 + random() % 30;
				at.push_back(end);
				counts.push_back(count);
				end += count;
			}
			// Listed out of the order they lie.
			std::vector<size_t> shuffled(at.size());
			std::iota(shuffled.begin(), shuffled.end(), size_t{ 0 });
			std::shuffle(shuffled.begin(), shuffled.end(), random);
			std::vector<uint64_t> listedAt;
			std::vector<uint64_t> listedCounts;
			for (const size_t i : shuffled) {
				listedAt.push_back(at[i]);
				listedCounts.push_back(counts[i]);
			}
			const uint64_t start = random() % 50;
			std::vector<uint64_t> from(end);
			std::iota(from.begin(), from.end(), uint64_t{ 1000 });
			auto packed = listedAt;
			const auto runs = MeshStreaming::pack(packed, listedCounts, start);
			uint64_t total = 0;
			for (const uint64_t count : counts) {
				total += count;
			}
			std::vector<uint64_t> to(start + total, 0);
			for (const auto& run : runs) {
				ASSERT_LE(run.from + run.count, from.size());
				ASSERT_LE(run.to + run.count, to.size());
				std::copy_n(from.begin() + static_cast<std::ptrdiff_t>(run.from), run.count, to.begin() + static_cast<std::ptrdiff_t>(run.to));
			}
			for (size_t i = 0; i < listedAt.size(); ++i) {
				for (uint64_t unit = 0; unit < listedCounts[i]; ++unit) {
					ASSERT_EQ(to[packed[i] + unit], from[listedAt[i] + unit]) << "round " << round << ", range " << i;
				}
			}
			// Back to back from the start, in the order they lay (an empty one where another starts lies before it or after).
			uint64_t next = start;
			for (size_t i = 0; i < at.size(); ++i) {
				if (counts[i] == 0) {
					continue;
				}
				const size_t listed = static_cast<size_t>(std::find(shuffled.begin(), shuffled.end(), i) - shuffled.begin());
				EXPECT_EQ(packed[listed], next);
				next += counts[i];
			}
			// A run each stretch the ranges lay in with no gap.
			size_t stretches = 0;
			uint64_t last = UINT64_MAX;
			for (size_t i = 0; i < at.size(); ++i) {
				if (counts[i] == 0) {
					continue;
				}
				stretches += at[i] != last ? 1 : 0;
				last = at[i] + counts[i];
			}
			EXPECT_EQ(runs.size(), stretches);
		}
	}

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

	// The pool as the device holds a streamed chain (MeshVaoRegistry, on the tests' None backend, driven by hand so the
	// engine's own plan does not run in between): its coarsest level alone at first, each level's entry where its indices
	// are, finer and coarser as asked, what is let go of given back once no frame in flight reads it, and a chain held by
	// what draws it by itself left as it is.
	TEST(MeshStreaming, PoolHoldsAChainAsAsked) {
		ASSERT_TRUE(MeshStreaming::on());
		auto mesh = ball(24, 48);
		const auto levels = levelsOf(mesh);
		const auto count = static_cast<uint32_t>(levels.size());
		ASSERT_GE(count, 3u);
		ASSERT_LT(count, kMostLevels);
		const LevelOrder order = levelOrder(levels, mesh.vertices.size());
		auto* registry = MeshVaoRegistry::instance();
		// What other tests left let go of given back first, and no change of theirs left to make.
		registry->streamPlan({}, 0);
		for (int i = 0; i < 4; ++i) {
			frame();
		}
		const auto [loadVertices, loadIndices] = MeshVaoRegistry::roomAtLoad(mesh);
		EXPECT_EQ(loadVertices, order.prefix[count - 1]);
		EXPECT_EQ(loadIndices, levels.back()->size());
		const auto before = registry->streamStatus();
		registry->initMeshes({ &mesh });
		const RenderMeshData data = registry->get(&mesh);
		ASSERT_NE(data.meshId, 0u);
		ASSERT_EQ(data.lodCount, count);
		const uint32_t id = data.meshId;
		const auto status = [&] { return registry->streamStatus(); };
		const auto vertexBytes = MeshVaoRegistry::kVertexBytes;
		const auto indexBytes = MeshVaoRegistry::kIndexBytes;
		EXPECT_EQ(status().fixedBytes - before.fixedBytes, loadVertices * vertexBytes + loadIndices * indexBytes);
		EXPECT_EQ(status().chains, before.chains + 1);

		// The indices each level's entries point at, past the coarser ones' in a piece.
		const auto pieceIndices = [&](const uint32_t level) {
			uint64_t sum = 0;
			for (uint32_t l = level; l + 1 < count; ++l) {
				sum += levels[l]->size();
			}
			return sum;
		};
		const auto expectHeld = [&](const uint32_t held) {
			const auto table = registry->meshTable(id, count);
			ASSERT_EQ(table.size(), count);
			for (uint32_t level = 0; level < count; ++level) {
				const auto& entry = table[level];
				EXPECT_EQ(entry.lodHeld, held) << "level " << level;
				EXPECT_EQ(entry.lodIndex, level);
				EXPECT_EQ(entry.indexCount, levels[level]->size());
				EXPECT_EQ(entry.vertexCount, order.prefix[level]);
				if (level + 1 == count || level < held) {
					EXPECT_EQ(entry.firstVertex, data.firstVertex) << "level " << level << ": where the coarsest lies";
					EXPECT_EQ(entry.firstIndex, data.firstIndex) << "level " << level;
				}
				else {
					EXPECT_NE(entry.firstVertex, data.firstVertex) << "level " << level << ": in the piece";
					EXPECT_EQ(entry.firstVertex, table[held].firstVertex);
					if (level + 2 < count) {
						EXPECT_EQ(entry.firstIndex, table[level + 1].firstIndex + table[level + 1].indexCount) << "level " << level;
					}
				}
			}
			const auto now = status();
			const uint64_t piece = held + 1 < count ? order.prefix[held] * vertexBytes + pieceIndices(held) * indexBytes : 0;
			EXPECT_EQ(now.streamedBytes - before.streamedBytes, piece);
		};
		expectHeld(count - 1);
		const auto changedHas = [&] {
			const auto changed = registry->takeChanged();
			return std::any_of(changed.begin(), changed.end(), [&](const auto& run) { return run.first == id && run.second == count; });
		};
		EXPECT_TRUE(changedHas());

		// Finest: a piece of every vertex and the finer levels' indices.
		registry->streamPlan({ { id, 0 } }, 0);
		EXPECT_EQ(registry->streamPending(), 1u);
		frame();
		EXPECT_EQ(registry->streamPending(), 0u);
		expectHeld(0);
		EXPECT_TRUE(changedHas());
		EXPECT_FALSE(registry->holds(id, 0)) << "sent with this frame: on the device from the next";
		frame();
		EXPECT_TRUE(registry->holds(id, 0));

		// Coarser, to the finest level short of the coarsest: the piece's end let go of, given back once the frames in flight
		// (two) and the one sent up after it are done -- on the fourth after.
		const uint32_t coarse = count - 2;
		const auto retiredBefore = status().retiredBytes;
		registry->streamPlan({ { id, coarse } }, 1);
		EXPECT_EQ(registry->streamPending(), 0u) << "a level let go of waits for nothing";
		frame();
		expectHeld(coarse);
		const uint64_t tail = (order.prefix[0] - order.prefix[coarse]) * vertexBytes + (pieceIndices(0) - pieceIndices(coarse)) * indexBytes;
		EXPECT_EQ(status().retiredBytes - retiredBefore, tail);
		for (int i = 0; i < 3; ++i) {
			frame();
		}
		EXPECT_EQ(status().retiredBytes - retiredBefore, tail);
		frame();
		EXPECT_EQ(status().retiredBytes, retiredBefore);

		// Held by what draws it by itself a level finer: made that fine, then left as it is whatever the plan asks.
		{
			const uint32_t pin = coarse - 1;
			MeshStreaming::Held held({ { id, pin } });
			EXPECT_FALSE(held.ready());
			registry->streamPlan({ { id, pin } }, 0);
			frame();
			expectHeld(pin);
			EXPECT_FALSE(held.ready());
			frame();
			EXPECT_TRUE(held.ready());
			registry->streamPlan({ { id, count - 1 } }, 1);
			frame();
			expectHeld(pin);
			registry->streamPlan({ { id, 0 } }, 0);
			frame();
			expectHeld(pin);
		}
		// Let go of: back to its coarsest alone.
		registry->streamPlan({ { id, count - 1 } }, 1);
		frame();
		expectHeld(count - 1);
		for (int i = 0; i < 4; ++i) {
			frame();
		}
		EXPECT_EQ(status().retiredBytes, retiredBefore);
		EXPECT_EQ(status().streamedBytes, before.streamedBytes);
	}

	// A frame sends no more than it may, one chain at least; the rest wait for the frames after it, counted as pending.
	TEST(MeshStreaming, PoolSendsAFramesWorthAtATime) {
		std::vector<Mesh<Vertex3D>> meshes;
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
		EXPECT_EQ(registry->streamPending(), 3u);
		const auto one = registry->meshTable(changes[0].first, 1);
		EXPECT_EQ(one[0].lodHeld, 0u);
		frame();
		EXPECT_EQ(registry->streamPending(), 0u);
		for (const auto& [id, level] : changes) {
			EXPECT_EQ(registry->meshTable(id, 1)[0].lodHeld, 0u);
		}
		// Let go of again, so the pool is as the other tests found it.
		for (auto& change : changes) {
			change.second = kMostLevels - 1;
		}
		registry->streamPlan(changes, changes.size());
		for (int i = 0; i < 5; ++i) {
			frame();
		}
	}

	// The pieces' region as large as the plan holds and an eighth more, the pieces in it each where its table entries say
	// and none over another, after what is put up for good; laid again smaller once the plan holds far less, what was let
	// go of left behind with the old buffers; and larger again as the plan asks.
	TEST(MeshStreaming, PoolFollowsWhatThePlanHolds) {
		std::vector<Mesh<Vertex3D>> meshes;
		for (int i = 0; i < 4; ++i) {
			meshes.push_back(ball(120, 240));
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
			for (int i = 0; i < 8 && registry->streamPending() > 0; ++i) {
				frame();
			}
			ASSERT_EQ(registry->streamPending(), 0u);
		};
		const auto fitsThePlan = [&](const char* when) {
			const auto status = registry->streamStatus();
			EXPECT_EQ(status.capacityBytes, status.fixedRoomBytes + status.pieceRoomBytes) << when;
			EXPECT_GE(status.pieceRoomBytes, status.streamedBytes + status.retiredBytes) << when;
			EXPECT_LE(status.pieceRoomBytes, status.plannedBytes + status.plannedBytes / 8 + 16) << when;
			return status;
		};
		// Each finest piece where its entries say: after every coarsest level, none over another.
		const auto piecesApart = [&] {
			uint32_t homes = 0;
			for (const auto& one : data) {
				homes = (std::max)(homes, one.firstVertex);
			}
			std::vector<std::pair<uint32_t, uint32_t>> pieces;
			for (const auto& one : data) {
				const auto entry = registry->meshEntry(one.meshId);
				ASSERT_EQ(entry.lodHeld, 0u);
				EXPECT_GT(entry.firstVertex, homes);
				pieces.emplace_back(entry.firstVertex, entry.firstVertex + entry.vertexCount);
			}
			std::sort(pieces.begin(), pieces.end());
			for (size_t i = 1; i < pieces.size(); ++i) {
				EXPECT_LE(pieces[i - 1].second, pieces[i].first);
			}
		};

		askAll(true);
		const auto whole = fitsThePlan("held finest");
		piecesApart();

		// Let go of: a frame to coarsen, the next lays the region again for what the plan holds now.
		const auto relaid = whole.relaid;
		askAll(false);
		frame();
		frame();
		const auto coarse = fitsThePlan("held coarsest");
		EXPECT_GT(coarse.relaid, relaid);
		EXPECT_LT(coarse.pieceRoomBytes, whole.pieceRoomBytes / 2);
		EXPECT_EQ(coarse.retiredBytes, 0u) << "left behind with the old buffers";

		// Finer again: the region as large as the plan.
		askAll(true);
		fitsThePlan("finest again");
		piecesApart();
		askAll(false);
		for (int i = 0; i < 5; ++i) {
			frame();
		}
	}
}
