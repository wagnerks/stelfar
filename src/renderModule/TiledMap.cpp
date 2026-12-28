#include "renderModule/TiledMap.h"

#include <algorithm>
#include <cstring>
#include <string_view>
#include <unordered_map>

namespace SFE::Render {
	TiledMap tiledMap(const std::vector<float>& texels, const uint32_t side, const uint32_t layers) {
		TiledMap map;
		if (side == 0 || layers == 0 || layers > TiledMap::kLayers || texels.size() < size_t{ side } * side * layers * 4) {
			return map;
		}
		constexpr uint32_t kHeld = TiledMap::kTile + 1;
		constexpr size_t kTileFloats = size_t{ kHeld } * kHeld * 4;
		const uint32_t columns = (side + TiledMap::kTile - 1) / TiledMap::kTile;
		std::vector<float> table(size_t{ columns } * columns * 4, 0.f);
		std::vector<float> held;
		std::vector<float> tile(kTileFloats);
		std::unordered_multimap<size_t, uint32_t> known; // by what they hold
		for (uint32_t layer = 0; layer < layers; ++layer) {
			const float* from = texels.data() + size_t{ side } * side * layer * 4;
			for (uint32_t row = 0; row < columns; ++row) {
				for (uint32_t column = 0; column < columns; ++column) {
					for (uint32_t y = 0; y < kHeld; ++y) {
						const uint32_t v = (std::min)(row * TiledMap::kTile + y, side - 1);
						for (uint32_t x = 0; x < kHeld; ++x) {
							const uint32_t u = (std::min)(column * TiledMap::kTile + x, side - 1);
							std::memcpy(&tile[(size_t{ y } * kHeld + x) * 4], from + (size_t{ v } * side + u) * 4, 4 * sizeof(float));
						}
					}
					const size_t hash = std::hash<std::string_view>{}({ reinterpret_cast<const char*>(tile.data()), kTileFloats * sizeof(float) });
					uint32_t number = map.tiles;
					for (auto [it, end] = known.equal_range(hash); it != end; ++it) {
						if (std::memcmp(held.data() + it->second * kTileFloats, tile.data(), kTileFloats * sizeof(float)) == 0) {
							number = it->second;
							break;
						}
					}
					if (number == map.tiles) {
						known.emplace(hash, number);
						held.insert(held.end(), tile.begin(), tile.end());
						++map.tiles;
					}
					table[(size_t{ row } * columns + column) * 4 + layer] = static_cast<float>(number);
				}
			}
		}
		// As many side by side as make it about square, no wider than the table asks for or 2048 texels.
		uint32_t across = 1;
		while (across * across < map.tiles) {
			++across;
		}
		across = (std::min)((std::max)(across, columns / kHeld), 2048u / kHeld);
		const uint32_t first = 1 + columns;
		map.width = (std::max)({ across * kHeld, columns, 2u });
		map.height = first + (map.tiles + across - 1) / across * kHeld;
		map.texels.assign(size_t{ map.width } * map.height * 4, 0.f);
		map.texels[0] = static_cast<float>(side);
		map.texels[1] = static_cast<float>(first);
		map.texels[2] = static_cast<float>(across);
		for (uint32_t row = 0; row < columns; ++row) {
			std::copy_n(table.begin() + size_t{ row } * columns * 4, size_t{ columns } * 4, map.texels.begin() + size_t{ 1 + row } * map.width * 4);
		}
		for (uint32_t number = 0; number < map.tiles; ++number) {
			for (uint32_t y = 0; y < kHeld; ++y) {
				const size_t to = (size_t{ first + number / across * kHeld + y } * map.width + number % across * kHeld) * 4;
				std::copy_n(held.begin() + number * kTileFloats + size_t{ y } * kHeld * 4, size_t{ kHeld } * 4, map.texels.begin() + to);
			}
		}
		return map;
	}
}
