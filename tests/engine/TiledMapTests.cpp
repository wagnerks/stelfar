#include <gtest/gtest.h>

#include <algorithm>
#include <vector>

#include "renderModule/TiledMap.h"

// A map held in tiles gives back what it was made of, texel for texel, and holds what says the same once.
namespace SFE::TiledMapTests {
	using Render::TiledMap;

	// One number of the map's texel `x`, `y` of `layer` as sfe_tiled_map.glsl finds it, `alongX`, `alongY` texels further on.
	float at(const TiledMap& map, const int layer, const int x, const int y, const int alongX = 0, const int alongY = 0) {
		const auto texel = [&](const int u, const int v) { return map.texels.data() + (static_cast<size_t>(v) * map.width + u) * 4; };
		const float* of = texel(0, 0);
		constexpr int tile = TiledMap::kTile;
		const int number = static_cast<int>(texel(x / tile, 1 + y / tile)[layer] + 0.5f);
		const int across = static_cast<int>(of[2]);
		return texel(number % across * (tile + 1) + x % tile + alongX, static_cast<int>(of[1]) + number / across * (tile + 1) + y % tile + alongY)[0];
	}

	std::vector<float> mapOf(const int side, const int layers, const auto& value) {
		std::vector<float> texels(static_cast<size_t>(side) * side * layers * 4, 0.f);
		for (int layer = 0; layer < layers; ++layer) {
			for (int y = 0; y < side; ++y) {
				for (int x = 0; x < side; ++x) {
					texels[((static_cast<size_t>(layer) * side + y) * side + x) * 4] = value(layer, x, y);
				}
			}
		}
		return texels;
	}

	TEST(TiledMap, EveryTexelAndTheNextAlongItAreAsGiven) {
		// A side that is not whole tiles, every texel its own.
		constexpr int side = 101;
		const auto value = [](const int layer, const int x, const int y) { return static_cast<float>(layer * 100000 + y * 101 + x + 1); };
		const auto map = Render::tiledMap(mapOf(side, 3, value), side, 3);
		ASSERT_EQ(map.texels.size(), static_cast<size_t>(map.width) * map.height * 4);
		EXPECT_EQ(map.texels[0], static_cast<float>(side));
		for (int layer = 0; layer < 3; ++layer) {
			for (int y = 0; y < side; ++y) {
				for (int x = 0; x < side; ++x) {
					ASSERT_EQ(at(map, layer, x, y), value(layer, x, y)) << layer << " " << x << " " << y;
					// Past the map's edge, its edge again.
					ASSERT_EQ(at(map, layer, x, y, 1, 0), value(layer, (std::min)(x + 1, side - 1), y));
					ASSERT_EQ(at(map, layer, x, y, 1, 1), value(layer, (std::min)(x + 1, side - 1), (std::min)(y + 1, side - 1)));
				}
			}
		}
	}

	TEST(TiledMap, WhatSaysNothingIsHeldOnce) {
		constexpr int side = 2048;
		const auto value = [](const int layer, const int x, const int y) { return layer == 1 && x == 700 && y == 40 ? 5.f : 0.f; };
		const auto map = Render::tiledMap(mapOf(side, 4, value), side, 4);
		EXPECT_EQ(map.tiles, 2u);
		EXPECT_LT(map.texels.size() * sizeof(float), size_t{ 200 } << 10);
		EXPECT_EQ(at(map, 1, 700, 40), 5.f);
		EXPECT_EQ(at(map, 1, 701, 40), 0.f);
		EXPECT_EQ(at(map, 0, 700, 40), 0.f);
	}

	TEST(TiledMap, OfNothingIsNothing) {
		EXPECT_TRUE(Render::tiledMap({}, 0, 1).texels.empty());
		EXPECT_TRUE(Render::tiledMap(std::vector<float>(16, 0.f), 4, 1).texels.empty()) << "fewer texels than the side says";
	}
}
