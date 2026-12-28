#include <gtest/gtest.h>

#include "renderModule/BufferRoom.h"

// How large a buffer is held as its need changes from frame to frame (Render::BufferRoom).
namespace SFE::BufferRoomTests {
	using Render::BufferRoom;

	constexpr size_t kSpare = 16;

	TEST(BufferRoom, AlwaysHoldsWhatIsNeeded) {
		BufferRoom room;
		size_t needed = 7;
		for (int frame = 0; frame < 20000; ++frame) {
			needed = (needed * 1103515245u + 12345u) % 100000u;
			// Quiet stretches between, long enough to be made smaller in.
			const size_t now = frame / 700 % 2 == 0 ? needed : needed / 50;
			ASSERT_GE(room.fit(now, kSpare), now) << "frame " << frame;
		}
	}

	TEST(BufferRoom, ALittleMoreIsNoNewBuffer) {
		BufferRoom room;
		const size_t held = room.fit(1000, kSpare);
		EXPECT_EQ(room.fit(1100, kSpare), held);
		EXPECT_EQ(room.fit(1200, kSpare), held);
		EXPECT_GT(room.fit(2000, kSpare), held);
	}

	// A far jump asks for much for a few frames: given back once it has stood empty for a while, and no sooner.
	TEST(BufferRoom, APeakIsGivenBackAfterAWhile) {
		BufferRoom room;
		room.fit(1000, kSpare);
		const size_t peak = room.fit(100000, kSpare);
		for (uint32_t frame = 1; frame < BufferRoom::kPatience; ++frame) {
			ASSERT_EQ(room.fit(1000, kSpare), peak);
		}
		const size_t after = room.fit(1000, kSpare);
		EXPECT_LT(after, 1400u);
		EXPECT_GE(after, 1000u);
	}

	// One look at the full meadow now and then keeps the room for it: it is not made anew at each turn of the head.
	TEST(BufferRoom, ANeedThatComesBackKeepsItsRoom) {
		BufferRoom room;
		const size_t held = room.fit(100000, kSpare);
		for (int turn = 0; turn < 20; ++turn) {
			for (uint32_t frame = 1; frame < BufferRoom::kPatience; ++frame) {
				ASSERT_EQ(room.fit(1000, kSpare), held);
			}
			ASSERT_EQ(room.fit(90000, kSpare), held);
		}
	}

	TEST(BufferRoom, ASteadyNeedNeverMakesItAnew) {
		for (const size_t needed : { size_t{ 0 }, size_t{ 1 }, size_t{ 5000 } }) {
			BufferRoom one;
			const size_t held = one.fit(needed, kSpare);
			for (uint32_t frame = 0; frame < 3 * BufferRoom::kPatience; ++frame) {
				ASSERT_EQ(one.fit(needed, kSpare), held) << needed;
			}
		}
	}
}
