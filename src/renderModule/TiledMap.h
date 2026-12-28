#pragma once

#include <cstdint>
#include <vector>

namespace SFE::Render {
	// A map of numbers over a large square (RGBA32F, one or more layers of it: a land's ways, its water, how its vertices
	// are moved) held in tiles, one of each kind there is: over most of a large map nothing is said, and every tile of
	// that nothing is one tile. Read on the device by sfe_tiled_map.glsl, texel for texel what was given.
	//
	// The texture: its first texel the map's side in texels, the tiles' first row, how many lie side by side; from row 1 the
	// table, a texel a tile of the map, the number of its tile in each layer; then the tiles, kTile texels a side and one
	// more of the next tile's along x and y (the map's edge again at its end), so four texels round a point are one tile's.
	struct TiledMap {
		static constexpr uint32_t kTile = 32;  // kSfeTiledMapTile
		static constexpr uint32_t kLayers = 4; // at most: a table's texel has a number a layer

		uint32_t width = 0;
		uint32_t height = 0;
		std::vector<float> texels; // RGBA
		uint32_t tiles = 0; // held
	};

	// `texels`: `layers` squares of `side` x `side` texels of four numbers, one after another. Any thread.
	TiledMap tiledMap(const std::vector<float>& texels, uint32_t side, uint32_t layers);
}
