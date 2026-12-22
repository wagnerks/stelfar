#include <cmath>
#include <cstdint>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/TextureStreamingPlan.h"

namespace SFE::EngineTests {
	using AssetsModule::TextureStreaming::Change;
	using AssetsModule::TextureStreaming::Fit;
	using AssetsModule::TextureStreaming::heldBytes;
	using AssetsModule::TextureStreaming::pixelsPerUv;
	using AssetsModule::TextureStreaming::plan;
	using AssetsModule::TextureStreaming::PlanSettings;
	using AssetsModule::TextureStreaming::Streamed;
	using AssetsModule::TextureStreaming::wantedLevel;

	namespace {
		constexpr uint64_t kMiB = 1024ull * 1024ull;

		// A 2048 x 2048 BC7 picture (a byte a texel), its tail from 128 texels: level 4; `seen` of its need asked by users seen.
		Streamed picture(const uint32_t first, const float need, const double wanted = 0.0, const float seen = 0.f) {
			Streamed texture;
			texture.width = 2048;
			texture.height = 2048;
			texture.format = Render::TextureFormat::BC7_UNORM;
			texture.levels = 12;
			texture.tail = 4;
			texture.first = first;
			texture.need = need;
			texture.seen = seen;
			texture.wanted = wanted;
			return texture;
		}

		// Only the unseen's share below whole: what a texture no user of which was seen asks for.
		Fit unseen(const float share) {
			return { 1.f, share };
		}

		// The pixels a metre covers a metre away on a screen 1080 lines high, 60 degrees from top to bottom.
		const float kPixelsPerMetre = 540.f / std::tan(3.14159265f / 6.f);

		// The changes applied as if each were done at once, `rounds` plans in a row; the textures as they are left, `fit` the
		// last plan's.
		std::vector<Streamed> settle(std::vector<Streamed> textures, const PlanSettings& settings, Fit& fit, const int rounds = 50) {
			fit = {};
			for (int round = 0; round < rounds; ++round) {
				const auto next = plan(textures, settings, fit, 100.0 + round);
				fit = next.fit;
				if (next.changes.empty()) {
					break;
				}
				for (const auto& change : next.changes) {
					textures[change.texture].first = change.first;
				}
			}
			return textures;
		}
	}

	// A surface whose UV unit spans a metre, 2048 texels to its unit, seen nearer and further on a 1080 line screen: the
	// levels asked for halve as the distance doubles, never past the tail, and the nearest asks for the whole.
	TEST(TextureStreaming, LevelsAskedAtADistance) {
		const auto levelAt = [](const float distance) {
			return wantedLevel(picture(4, pixelsPerUv(distance, 0.1f, kPixelsPerMetre, 1.f, 1.f)), Fit{});
		};
		EXPECT_EQ(levelAt(0.5f), 0u);  // 1870 pixels to the unit: only the whole has as many
		EXPECT_EQ(levelAt(1.f), 1u);   // 935: 1024 texels are enough
		EXPECT_EQ(levelAt(4.f), 3u);   // 234: 256
		EXPECT_EQ(levelAt(16.f), 4u);  // 58: the tail's 128, never coarser
		EXPECT_EQ(levelAt(500.f), 4u);
		// A copy twice the size asks for a level finer; a texture repeated twice a unit a level coarser (the caller divides).
		EXPECT_EQ(wantedLevel(picture(4, pixelsPerUv(4.f, 0.1f, kPixelsPerMetre, 1.f, 2.f)), Fit{}), 2u);
		EXPECT_EQ(wantedLevel(picture(4, pixelsPerUv(4.f, 0.1f, kPixelsPerMetre, 1.f, 1.f) / 2.f), Fit{}), 4u);
		// Nothing asking: the tail. Held whole: the whole, whatever the fit.
		EXPECT_EQ(wantedLevel(picture(0, 0.f), Fit{}), 4u);
		auto pinned = picture(4, 0.f);
		pinned.pinned = true;
		EXPECT_EQ(wantedLevel(pinned, Fit{ 0.1f, 0.f }), 0u);
		// A share under 1 asks for that much of the need, never past the tail: a quarter two levels coarser, none the tail.
		EXPECT_EQ(wantedLevel(picture(4, 2048.f), unseen(0.25f)), 2u);
		EXPECT_EQ(wantedLevel(picture(4, 2048.f), unseen(0.f)), 4u);
		// A need just over a level's texels gives that level up at a share just under 1; one twice over it only at a half.
		EXPECT_EQ(wantedLevel(picture(4, 1100.f), unseen(0.9f)), 1u);
		EXPECT_EQ(wantedLevel(picture(4, 2048.f), unseen(0.9f)), 0u);
		// Seen: what its seen users ask for is held at the seen share, however little of the rest is.
		EXPECT_EQ(wantedLevel(picture(4, 2048.f, 0.0, 1024.f), unseen(0.f)), 1u);
		EXPECT_EQ(wantedLevel(picture(4, 2048.f, 0.0, 1024.f), Fit{ 0.5f, 0.f }), 2u);
		EXPECT_EQ(wantedLevel(picture(4, 2048.f, 0.0, 1024.f), Fit{}), 0u);
	}

	// What all ask for past the budget: the largest share of every need that fits. Asking alike, they give up a level
	// together.
	TEST(TextureStreaming, FitFitsTheBudget) {
		const std::vector<Streamed> textures{ picture(4, 2048.f), picture(4, 2048.f), picture(4, 2048.f) };
		PlanSettings settings;
		settings.budget = 5 * kMiB;
		const auto made = plan(textures, settings, Fit{}, 0.0);
		EXPECT_FLOAT_EQ(made.fit.unseen, 0.5f);
		EXPECT_FLOAT_EQ(made.fit.seen, 1.f);
		EXPECT_EQ(made.asked, 3 * heldBytes(textures[0], 1));
		EXPECT_LE(made.asked, settings.budget);
		settings.budget = 20 * kMiB;
		EXPECT_FLOAT_EQ(plan(textures, settings, Fit{}, 0.0).fit.unseen, 1.f);
		// Not even the tails fit: every one at its tail.
		settings.budget = 1;
		const auto none = plan(textures, settings, Fit{}, 0.0);
		EXPECT_FLOAT_EQ(none.fit.unseen, 0.f);
		EXPECT_FLOAT_EQ(none.fit.seen, 0.f);
		EXPECT_EQ(none.asked, 3 * heldBytes(textures[0], 4));
	}

	// Past the budget, what no seen user asks for gives way first, down to its tail, and what is seen keeps the whole; only
	// once the unseen are at their tails does the seen give way.
	TEST(TextureStreaming, UnseenGiveWayFirst) {
		const std::vector<Streamed> textures{ picture(4, 2048.f, 0.0, 2048.f), picture(4, 2048.f) };
		PlanSettings settings;
		settings.budget = heldBytes(textures[0], 0) + heldBytes(textures[1], 2);
		const auto made = plan(textures, settings, Fit{}, 0.0);
		EXPECT_FLOAT_EQ(made.fit.seen, 1.f);
		EXPECT_LT(made.fit.unseen, 1.f);
		EXPECT_EQ(wantedLevel(textures[0], made.fit), 0u);
		EXPECT_EQ(wantedLevel(textures[1], made.fit), 2u);
		EXPECT_LE(made.asked, settings.budget);

		settings.budget = heldBytes(textures[0], 1) + heldBytes(textures[1], 4);
		const auto tight = plan(textures, settings, Fit{}, 0.0);
		EXPECT_FLOAT_EQ(tight.fit.unseen, 0.f);
		EXPECT_FLOAT_EQ(tight.fit.seen, 0.5f);
		EXPECT_EQ(wantedLevel(textures[0], tight.fit), 1u);
		EXPECT_EQ(wantedLevel(textures[1], tight.fit), 4u);
	}

	// Past the budget by a little, only the texture whose need is least over its level's texels gives that level up: the
	// near one, asking for twice what the next level has, keeps the whole.
	TEST(TextureStreaming, LeastOverGivesUpFirst) {
		const std::vector<Streamed> textures{ picture(4, 4000.f), picture(4, 1100.f) };
		PlanSettings settings;
		settings.budget = heldBytes(textures[0], 0) + heldBytes(textures[1], 1) + kMiB / 4;
		const auto made = plan(textures, settings, Fit{}, 0.0);
		EXPECT_LT(made.fit.unseen, 1.f);
		EXPECT_GT(made.fit.unseen, 0.9f);
		EXPECT_EQ(wantedLevel(textures[0], made.fit), 0u);
		EXPECT_EQ(wantedLevel(textures[1], made.fit), 1u);
		EXPECT_LE(made.asked, settings.budget);
	}

	// The fit raised again only as far as fits well inside the budget: no going back and forth on its edge.
	TEST(TextureStreaming, FitRisesOnlyWellInside) {
		const std::vector<Streamed> textures{ picture(1, 2048.f) };
		PlanSettings settings;
		settings.lowerAt = 0.9f;
		settings.budget = heldBytes(textures[0], 0) + heldBytes(textures[0], 0) / 20; // the whole is 95% of it
		EXPECT_FLOAT_EQ(plan(textures, settings, unseen(0.5f), 0.0).fit.unseen, 0.5f);
		EXPECT_FLOAT_EQ(plan(textures, settings, Fit{}, 0.0).fit.unseen, 1.f);
		// From lower, as far as well inside: the level below the whole, not the whole on the edge.
		EXPECT_FLOAT_EQ(plan(textures, settings, unseen(0.2f), 0.0).fit.unseen, 0.5f);
		settings.budget = heldBytes(textures[0], 0) * 2; // half of it
		EXPECT_FLOAT_EQ(plan(textures, settings, unseen(0.5f), 0.0).fit.unseen, 1.f);
	}

	// Room made for a finer level by letting go of levels no longer asked for, the longest unasked first, and only as much
	// as it needs: the drops come before the read in the plan.
	TEST(TextureStreaming, EvictsLongestUnaskedFirst) {
		const std::vector<Streamed> textures{
			picture(0, 0.f, 10.0), // whole, unasked since 10 s
			picture(0, 0.f, 20.0), // whole, unasked since 20 s
			picture(4, 2048.f),    // its tail, asked whole
		};
		PlanSettings settings;
		settings.keepSeconds = 60.0;
		settings.budget = 12 * kMiB;
		const auto made = plan(textures, settings, Fit{}, 25.0);
		ASSERT_EQ(made.changes.size(), 2u);
		EXPECT_EQ(made.changes[0].texture, 0u);
		EXPECT_EQ(made.changes[0].first, 4u);
		EXPECT_EQ(made.changes[1].texture, 2u);
		EXPECT_EQ(made.changes[1].first, 0u);

		// Less room: both let go of, the older first; with two changes at once the read waits.
		settings.budget = 6 * kMiB;
		settings.maxChanges = 2;
		const auto tight = plan(textures, settings, Fit{}, 25.0);
		ASSERT_EQ(tight.changes.size(), 2u);
		EXPECT_EQ(tight.changes[0].texture, 0u);
		EXPECT_EQ(tight.changes[1].texture, 1u);
	}

	// With room enough, levels unasked are kept for keepSeconds and let go of after.
	TEST(TextureStreaming, KeepsUnaskedWhileThereIsRoom) {
		const std::vector<Streamed> textures{ picture(0, 0.f, 0.0), picture(0, 0.f, 90.0) };
		PlanSettings settings;
		settings.keepSeconds = 60.0;
		settings.budget = 64 * kMiB;
		const auto made = plan(textures, settings, Fit{}, 100.0);
		ASSERT_EQ(made.changes.size(), 1u);
		EXPECT_EQ(made.changes[0].texture, 0u);
		EXPECT_EQ(made.changes[0].first, 4u);
	}

	// A texture held for a reader of its own keeps the levels that shows whatever the budget and the fit, and no finer than
	// they take: read in with no room at all, never let go of for the others, and its tail once nothing holds it.
	TEST(TextureStreaming, HeldAsFineAsItsReaderShows) {
		auto held = picture(4, 0.f);
		held.held = 400.f; // 512 texels
		EXPECT_EQ(wantedLevel(held, Fit{ 0.f, 0.f }), 2u);
		PlanSettings settings;
		settings.budget = 1;
		const auto read = plan({ held }, settings, Fit{}, 0.0);
		ASSERT_EQ(read.changes.size(), 1u);
		EXPECT_EQ(read.changes[0].first, 2u);

		// Asked for finer by the screen too, with no room for that: as far as it is held.
		auto both = held;
		both.need = both.seen = 2048.f;
		both.first = 4;
		const auto most = plan({ both }, settings, Fit{}, 0.0);
		ASSERT_EQ(most.changes.size(), 1u);
		EXPECT_EQ(most.changes[0].first, 2u);

		held.first = 2;
		EXPECT_TRUE(plan({ held }, settings, Fit{}, 1000.0).changes.empty());
		held.held = 0.f;
		const auto dropped = plan({ held }, settings, Fit{}, 1000.0);
		ASSERT_EQ(dropped.changes.size(), 1u);
		EXPECT_EQ(dropped.changes[0].first, 4u);
	}

	// A texture held whole is read whole whatever the budget; one being changed is left alone and counts against the
	// changes at once.
	TEST(TextureStreaming, PinnedAndBusy) {
		auto pinned = picture(4, 0.f);
		pinned.pinned = true;
		PlanSettings settings;
		settings.budget = kMiB;
		const auto made = plan({ pinned }, settings, Fit{}, 0.0);
		ASSERT_EQ(made.changes.size(), 1u);
		EXPECT_EQ(made.changes[0].first, 0u);

		std::vector<Streamed> many(6, picture(4, 2048.f));
		many[0].busy = true;
		many[1].busy = true;
		settings.budget = 64 * kMiB;
		settings.maxChanges = 4;
		const auto some = plan(many, settings, Fit{}, 0.0);
		ASSERT_EQ(some.changes.size(), 2u);
		for (const auto& change : some.changes) {
			EXPECT_GE(change.texture, 2u);
		}
	}

	// Plans applied one after another settle: every texture at what is asked of it at the fit, the pool within the budget.
	TEST(TextureStreaming, SettlesWithinTheBudget) {
		std::vector<Streamed> textures;
		for (int i = 0; i < 40; ++i) {
			const float distance = 0.5f + static_cast<float>(i % 10) * 3.f;
			textures.push_back(picture(i % 3 == 0 ? 0u : 4u, pixelsPerUv(distance, 0.1f, kPixelsPerMetre, 1.f, 1.f), i));
		}
		PlanSettings settings;
		settings.budget = 24 * kMiB;
		settings.keepSeconds = 1000.0;
		Fit fit;
		const auto settled = settle(textures, settings, fit);
		const auto last = plan(settled, settings, fit, 200.0);
		EXPECT_TRUE(last.changes.empty());
		EXPECT_LE(last.held, settings.budget);
		for (const auto& texture : settled) {
			EXPECT_LE(texture.first, wantedLevel(texture, last.fit));
		}
	}
}
