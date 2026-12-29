#include <cmath>
#include <cstring>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/modelModule/VertexList.h"

namespace SFE::EngineTests {
	namespace {
		std::vector<Vertex3D> some(const size_t count, const float from = 0.f) {
			std::vector<Vertex3D> vertices(count);
			for (size_t i = 0; i < count; ++i) {
				auto& v = vertices[i];
				v.position = { from + static_cast<float>(i % 64) * 0.25f, static_cast<float>(i / 64) * 0.25f, std::sin(static_cast<float>(i)) };
				v.normal = { 0.f, 1.f, 0.f };
				v.texCoords = { static_cast<float>(i % 64) / 64.f, static_cast<float>(i / 64) / 64.f };
			}
			return vertices;
		}

		bool same(const VertexList<Vertex3D>& list, const std::vector<Vertex3D>& as) {
			const auto read = list.read();
			return read.size() == as.size() && std::memcmp(read.data(), as.data(), as.size() * sizeof(Vertex3D)) == 0;
		}
	}

	// Packed, a mesh's vertices are the same to the bit, and take a few times less.
	TEST(VertexList, PackedTheyAreTheSame) {
		const auto all = some(5000);
		VertexList<Vertex3D> list(all);
		EXPECT_TRUE(same(list, all));
		list.pack();
		EXPECT_TRUE(list.isPacked());
		EXPECT_EQ(list.size(), all.size());
		EXPECT_LT(list.bytes(), all.size() * sizeof(Vertex3D) / 3);
		EXPECT_TRUE(same(list, all));
		// An empty one stays so.
		VertexList<Vertex3D> none;
		none.pack();
		EXPECT_TRUE(none.empty());
		EXPECT_TRUE(none.read().empty());
	}

	// A copy shares what is packed; one edited is its own from then on, the other as it was.
	TEST(VertexList, ACopyEditedLeavesTheOther) {
		const auto all = some(300);
		VertexList<Vertex3D> list(all);
		list.pack();
		auto copy = list;
		EXPECT_EQ(copy.packed(), list.packed());
		copy.edit()[7].position.y = 100.f;
		EXPECT_FALSE(copy.isPacked());
		EXPECT_EQ(copy.read()[7].position.y, 100.f);
		EXPECT_TRUE(same(list, all));
	}

	// What is read is held for as long as whoever reads it holds it, whatever else is read meanwhile and even with the
	// list gone; and what nobody reads takes no more than kKept.
	TEST(VertexList, WhatIsReadOutlivesTheRest) {
		const auto all = some(20000);
		VertexList<Vertex3D>::Read read;
		{
			VertexList<Vertex3D> list(all);
			list.pack();
			read = list.read();
			EXPECT_EQ(list.read().data(), read.data()) << "read twice, unpacked once";
		}
		std::vector<VertexList<Vertex3D>> others;
		for (int i = 0; i < 40; ++i) {
			others.emplace_back(some(20000, static_cast<float>(i)));
			others.back().pack();
			EXPECT_EQ(others.back().read().size(), 20000u);
			EXPECT_LE(VertexPacking::kept(), VertexPacking::kKept);
		}
		EXPECT_EQ(std::memcmp(read.data(), all.data(), all.size() * sizeof(Vertex3D)), 0);
	}

	TEST(VertexList, ReadFromManyThreadsAtOnce) {
		std::vector<std::vector<Vertex3D>> as;
		std::vector<VertexList<Vertex3D>> lists;
		for (int i = 0; i < 24; ++i) {
			as.push_back(some(16000, static_cast<float>(i)));
			lists.emplace_back(as.back());
			lists.back().pack();
		}
		std::vector<int> wrong(8, 0);
		std::vector<std::thread> threads;
		for (size_t t = 0; t < wrong.size(); ++t) {
			threads.emplace_back([&, t] {
				for (size_t k = 0; k < 3 * lists.size(); ++k) {
					const size_t i = (k * (t + 1) + t) % lists.size();
					wrong[t] += !same(lists[i], as[i]);
				}
			});
		}
		for (auto& thread : threads) {
			thread.join();
		}
		EXPECT_EQ(wrong, std::vector<int>(8, 0));
	}

	// Bytes that are no packed vertices give none.
	TEST(VertexList, BrokenBytesGiveNothing) {
		const VertexList<Vertex3D> list(VertexPacking::packed(100, sizeof(Vertex3D), { 1, 2, 3 }));
		EXPECT_TRUE(list.read().empty());
	}
}
