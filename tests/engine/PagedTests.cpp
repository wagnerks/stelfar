#include <map>
#include <random>

#include <gtest/gtest.h>

#include "core/Paged.h"
#include "mathModule/Affine.h"
#include "mathModule/MatrixOperations.h"

namespace SFE::EngineTests {
	// Whatever is taken and erased, the table holds what a map told of the same holds, and walks it in the same order.
	TEST(Paged, HoldsWhatAMapHolds) {
		Paged<int, 64> table;
		std::map<uint32_t, int> map;
		std::mt19937 rng(7);
		for (int step = 0; step < 20000; ++step) {
			const uint32_t at = rng() % 1000 * (rng() % 8 == 0 ? 37 : 1);
			if (rng() % 2) {
				table.take(at) = step;
				map[at] = step;
			}
			else {
				EXPECT_EQ(table.erase(at), map.erase(at) == 1);
			}
			ASSERT_EQ(table.size(), map.size());
		}
		auto it = map.begin();
		table.each([&](const uint32_t at, const int value) {
			ASSERT_NE(it, map.end());
			EXPECT_EQ(at, it->first);
			EXPECT_EQ(value, it->second);
			++it;
		});
		EXPECT_EQ(it, map.end());
		for (uint32_t at = 0; at < 40000; ++at) {
			ASSERT_EQ(table.contains(at), map.contains(at)) << at;
		}
	}

	// A page is there while something is in it, and what was erased from it reads as a new value where the page goes up whole.
	TEST(Paged, APageGoesWithTheLastOfIt) {
		Paged<int, 64> table;
		EXPECT_EQ(table.pages(), 0u);
		table.take(5) = 1;
		table.take(200) = 2;
		table.take(201) = 3;
		EXPECT_EQ(table.pages(), 4u);
		EXPECT_EQ(table.page(1), nullptr);
		ASSERT_NE(table.page(3), nullptr);
		table.erase(200);
		EXPECT_EQ(table.page(3)[200 - 192], 0);
		EXPECT_EQ(table.page(3)[201 - 192], 3);
		int* const stays = table.find(5);
		table.take(100000) = 4;
		EXPECT_EQ(table.find(5), stays) << "a value moved as the table grew";
		table.erase(100000);
		table.erase(201);
		EXPECT_EQ(table.pages(), 1u);
		EXPECT_EQ(table.take(201), 0) << "the value erased came back";
		table.clear();
		EXPECT_TRUE(table.empty());
		EXPECT_EQ(table.find(5), nullptr);
	}

	// A place kept without its last row is the matrix it was made of, to the bit.
	TEST(Affine, GivesBackTheMatrixItWasMadeOf) {
		std::mt19937 rng(3);
		std::uniform_real_distribution<float> any(-300.f, 300.f);
		for (int i = 0; i < 1000; ++i) {
			const Math::Mat4 m = Math::translate(Math::Mat4{ 1.f }, Math::Vec3{ any(rng), any(rng), any(rng) })
				* Math::Quaternion<float>::fromEulerDegrees({ any(rng), any(rng), any(rng) }).toMat4() * Math::scale(Math::Mat4{ 1.f }, Math::Vec3{ any(rng), any(rng), any(rng) });
			const Math::Mat4 back = Math::Affine::of(m).matrix();
			for (int c = 0; c < 4; ++c) {
				for (int r = 0; r < 4; ++r) {
					ASSERT_EQ(back[c][r], m[c][r]);
				}
			}
		}
	}
}
