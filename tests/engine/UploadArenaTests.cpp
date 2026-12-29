#include <gtest/gtest.h>

#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include "rhi/UploadArena.h"

// SFE::Render::UploadArena: the memory a write asked off the device's thread is copied into once. Chunks here are plain
// heap blocks; what is held is when a chunk is taken from again and when one is let go of.
namespace SFE::EngineTests {
	using Render::UploadArena;

	namespace {
		constexpr size_t kChunk = 1024;

		struct Counted {
			int made = 0;
			int freed = 0;
			UploadArena arena{ kChunk,
				[this](size_t size, UploadArena::Chunk& out) {
					out.data = static_cast<uint8_t*>(std::malloc(size));
					out.size = size;
					out.native = out.data;
					++made;
					return out.data != nullptr;
				},
				[this](UploadArena::Chunk& chunk) {
					std::free(chunk.data);
					++freed;
				} };
		};
	}

	TEST(UploadArena, SlicesOfOneChunkFollowEachOtherAligned) {
		Counted c;
		const auto a = c.arena.take(10, 16);
		const auto b = c.arena.take(10, 16);
		ASSERT_TRUE(a);
		ASSERT_TRUE(b);
		EXPECT_EQ(a.chunk, b.chunk);
		EXPECT_EQ(a.offset, 0u);
		EXPECT_EQ(b.offset, 16u);
		EXPECT_EQ(c.made, 1);
	}

	// A chunk is taken from again only once every slice of it is back and the GPU is past the mark each came back with.
	TEST(UploadArena, AChunkIsReusedOnlyOnceEverySliceIsBackAndDone) {
		Counted c;
		// 500 bytes at 16: two to a chunk of 1024, the third in the next.
		const auto a = c.arena.take(500, 16);
		const auto a2 = c.arena.take(500, 16);
		const auto b = c.arena.take(500, 16);
		EXPECT_EQ(a.chunk, a2.chunk);
		EXPECT_NE(a.chunk, b.chunk);
		c.arena.giveBack(a, 5);
		c.arena.giveBack(a2, 5);
		c.arena.collect(4);
		const auto b2 = c.arena.take(500, 16);
		const auto d = c.arena.take(500, 16); // a's chunk not done: a third
		EXPECT_EQ(c.made, 3);
		c.arena.collect(5);
		const auto d2 = c.arena.take(500, 16);
		const auto e = c.arena.take(500, 16); // now a's again
		EXPECT_EQ(e.chunk, a.chunk);
		EXPECT_EQ(c.made, 3);
		for (const auto& slice : { b, b2, d, d2, e }) {
			c.arena.giveBack(slice, 1);
		}
	}

	// A write bigger than half a chunk gets one of its own, let go of (not kept) once done with.
	TEST(UploadArena, ABigWriteHasAChunkOfItsOwnLetGoOfAfter) {
		Counted c;
		const auto big = c.arena.take(kChunk * 3, 16);
		ASSERT_TRUE(big);
		EXPECT_EQ(big.offset, 0u);
		EXPECT_EQ(c.arena.chunksMade(), 1u);
		const auto small = c.arena.take(8, 16);
		EXPECT_NE(small.chunk, big.chunk) << "a small write went into a big write's own chunk";
		c.arena.giveBack(big, 2);
		c.arena.collect(1);
		EXPECT_EQ(c.freed, 0);
		c.arena.collect(2);
		EXPECT_EQ(c.freed, 1);
		EXPECT_EQ(c.arena.chunksMade(), 1u);
		c.arena.giveBack(small, 2);
	}

	// What a load took and the frames after it do not need goes back: a chunk free for kPatience collects is let go of, one
	// taken from meanwhile is not, and its place serves a chunk made later.
	TEST(UploadArena, AChunkThatStandsFreeIsLetGoOf) {
		Counted c;
		std::vector<UploadArena::Slice> load;
		for (int i = 0; i < 8; ++i) {
			load.push_back(c.arena.take(500, 16)); // two to a chunk: four chunks, the last left open
		}
		const auto open = c.arena.take(500, 16); // the fifth
		for (const auto& slice : load) {
			c.arena.giveBack(slice, 1);
		}
		EXPECT_EQ(c.arena.chunksMade(), 5u);
		for (uint32_t frame = 0; frame < UploadArena::kPatience; ++frame) {
			c.arena.collect(1);
		}
		EXPECT_EQ(c.freed, 0) << "let go of before it stood free that long";
		c.arena.collect(1);
		EXPECT_EQ(c.freed, 4);
		EXPECT_EQ(c.arena.chunksMade(), 1u);
		c.arena.giveBack(open, 2);
		const auto beside = c.arena.take(500, 16);
		const auto next = c.arena.take(500, 16);
		EXPECT_NE(next.chunk, beside.chunk);
		EXPECT_LT(next.chunk, 5u) << "the place of one let go of was not taken again";
		c.arena.giveBack(beside, 3);
		c.arena.giveBack(next, 3);
	}

	// Many threads take slices at once: none overlaps another, and each keeps what its thread wrote.
	TEST(UploadArena, SlicesTakenOnManyThreadsNeverOverlap) {
		Counted c;
		constexpr int kThreads = 8;
		constexpr int kEach = 200;
		std::vector<std::vector<UploadArena::Slice>> taken(kThreads);
		std::vector<std::thread> threads;
		for (int t = 0; t < kThreads; ++t) {
			threads.emplace_back([&, t] {
				for (int i = 0; i < kEach; ++i) {
					const size_t size = 1 + static_cast<size_t>((t * 37 + i * 11) % 700);
					auto slice = c.arena.take(size, 16);
					if (slice) {
						std::memset(slice.data, t * kEach + i, size);
						taken[t].push_back(slice);
					}
				}
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}
		for (int t = 0; t < kThreads; ++t) {
			ASSERT_EQ(taken[t].size(), static_cast<size_t>(kEach));
			for (int i = 0; i < kEach; ++i) {
				const auto& slice = taken[t][i];
				const auto want = static_cast<uint8_t>(t * kEach + i);
				for (size_t b = 0; b < slice.size; ++b) {
					ASSERT_EQ(slice.data[b], want) << "thread " << t << " slice " << i << " overwritten at " << b;
				}
			}
		}
		for (const auto& slices : taken) {
			for (const auto& slice : slices) {
				c.arena.giveBack(slice, 1);
			}
		}
		c.arena.collect(1);
	}
}
