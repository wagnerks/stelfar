#include <map>
#include <random>
#include <set>

#include <gtest/gtest.h>

#include "renderModule/MovedTransforms.h"

// Where each object stood the frame before, kept of those alone that move (Render::MovedTransforms): what a frame's
// staged matrices come to, followed over many frames against a plain table of every object's.
namespace SFE::MovedTransformsTests {
	using Render::MovedTransforms;
	using Staged = MovedTransforms::Staged;

	Math::Mat4 at(const float x) {
		Math::Mat4 m(1.f);
		m[3].x = x;
		return m;
	}

	Staged run(const size_t first, const std::vector<float>& xs, const bool previousToo = false) {
		Staged staged{ first, {}, previousToo };
		for (const float x : xs) {
			staged.matrices.push_back(at(x));
		}
		return staged;
	}

	// The device's tables as the plans leave them: each object's matrix, its word, and the movers' as they were.
	struct Tables {
		std::vector<float> now;
		std::vector<uint32_t> words;
		std::vector<float> before;
		std::vector<uint32_t> movers;

		explicit Tables(const size_t objects) : now(objects, 0.f), words(objects, 0u) {}

		void frame(std::vector<Staged> staged) {
			const auto plan = MovedTransforms::plan(std::move(staged), movers);
			for (const auto& straight : plan.straight) {
				for (size_t i = 0; i < straight.matrices.size(); ++i) {
					now[straight.first + i] = straight.matrices[i][3].x;
				}
			}
			for (const auto& slots : plan.slots) {
				for (size_t i = 0; i < slots.words.size(); ++i) {
					words[slots.first + i] = slots.words[i];
				}
			}
			ASSERT_EQ(plan.movers.size(), plan.matrices.size());
			before.clear();
			for (const auto mover : plan.movers) {
				before.push_back(now[mover]);
			}
			for (size_t i = 0; i < plan.movers.size(); ++i) {
				now[plan.movers[i]] = plan.matrices[i][3].x;
			}
			movers = plan.movers;
		}

		// As sfeModelBefore reads it.
		float was(const size_t object) const { return words[object] == 0 ? now[object] : before[words[object] - 1]; }
	};

	TEST(MovedTransforms, OneThatMovesIsKnownWhereItWas) {
		Tables tables(10);
		tables.frame({ run(0, { 1.f, 2.f, 3.f }, true) });
		EXPECT_FLOAT_EQ(tables.was(1), 2.f) << "it stood nowhere before";
		tables.frame({ run(1, { 5.f }) });
		EXPECT_FLOAT_EQ(tables.now[1], 5.f);
		EXPECT_FLOAT_EQ(tables.was(1), 2.f);
		EXPECT_FLOAT_EQ(tables.was(0), 1.f);
		// Stopped: where it stands is where it stood.
		tables.frame({});
		EXPECT_FLOAT_EQ(tables.was(1), 5.f);
		EXPECT_TRUE(tables.movers.empty());
	}

	// Staged as it moved and again as it joined the scene, in either order: no motion, and the last matrix stands.
	TEST(MovedTransforms, OneNewThisFrameHasNoMotion) {
		Tables tables(10);
		tables.frame({ run(3, { 7.f }), run(3, { 8.f }, true) });
		EXPECT_FLOAT_EQ(tables.now[3], 8.f);
		EXPECT_FLOAT_EQ(tables.was(3), 8.f);
		tables.frame({ run(4, { 1.f, 2.f, 3.f }, true), run(3, { 9.f, 4.f, 5.f, 6.f, 7.f }) });
		EXPECT_FLOAT_EQ(tables.now[5], 5.f);
		EXPECT_FLOAT_EQ(tables.was(5), 5.f);
		EXPECT_FLOAT_EQ(tables.now[3], 9.f);
		EXPECT_FLOAT_EQ(tables.was(3), 8.f);
		EXPECT_FLOAT_EQ(tables.now[7], 7.f);
	}

	// The same ones moving on write no word again: they keep their places.
	TEST(MovedTransforms, TheSameMoversKeepTheirWords) {
		const std::vector<uint32_t> before{ 2, 3, 9 };
		std::vector<Staged> staged{ run(2, { 1.f, 2.f }), run(9, { 3.f }) };
		EXPECT_TRUE(MovedTransforms::plan(staged, before).slots.empty());
		staged.push_back(run(5, { 4.f }));
		const auto plan = MovedTransforms::plan(staged, before);
		ASSERT_EQ(plan.slots.size(), 2u) << "the new one's, and the one after it";
		EXPECT_EQ(plan.slots[0].first, 5u);
		EXPECT_EQ(plan.slots[1].first, 9u);
	}

	// Whatever is staged, in whatever order, over many frames: every object stands where it was last put, and is known
	// where it stood the frame before, one new this frame where it stands.
	TEST(MovedTransforms, AgreesWithATableOfEveryObject) {
		constexpr size_t kObjects = 60;
		std::mt19937 random(7);
		const auto draw = [&](const size_t most) { return static_cast<size_t>(random() % most); };
		Tables tables(kObjects);
		std::vector<float> now(kObjects, 0.f);
		float next = 1.f;
		for (int frame = 0; frame < 3000; ++frame) {
			std::vector<float> was = now;
			std::set<size_t> fresh;
			std::vector<Staged> staged;
			for (size_t r = draw(6); r > 0; --r) {
				const size_t first = draw(kObjects);
				const size_t count = 1 + draw((std::min)(kObjects - first, size_t{ 12 }));
				const bool previousToo = draw(4) == 0;
				std::vector<float> xs;
				for (size_t i = 0; i < count; ++i) {
					xs.push_back(next);
					now[first + i] = next;
					next += 1.f;
					if (previousToo) {
						fresh.insert(first + i);
					}
				}
				staged.push_back(run(first, xs, previousToo));
			}
			tables.frame(std::move(staged));
			for (size_t object = 0; object < kObjects; ++object) {
				ASSERT_FLOAT_EQ(tables.now[object], now[object]) << "frame " << frame << " object " << object;
				ASSERT_FLOAT_EQ(tables.was(object), fresh.contains(object) ? now[object] : was[object]) << "frame " << frame << " object " << object;
			}
		}
	}
}
