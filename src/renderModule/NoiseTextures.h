#pragma once

#include <cstdint>
#include <vector>

namespace AssetsModule {
	class Texture;
}

// The noise the sky's clouds and the water's fine ripple are drawn with, made in code: the engine reads no texture file
// for them. Every one wraps round its tile on every axis, and comes out the same on every run (its own random numbers,
// seeded). RGBA8 texels, x fastest, then y, then z. Made on the engine's workers (Tasks::forEach), well under a second
// for all of them; any thread.
namespace SFE::Render::NoiseTextures {
	// What the sky's volumetric clouds are carved from (sfe_clouds.glsl).
	// 128^3: r Perlin-Worley (billowy Perlin dilated by Worley: round heaps that still join up), g, b, a Worley at 4, 8 and
	// 16 cells a tile (each a three-octave sum, inverted: 1 in a cell's middle) -- the lumps the heaps are piled of.
	constexpr uint32_t kCloudShapeSide = 128;
	std::vector<uint8_t> cloudShape();
	// 32^3: r, g, b Worley at 2, 4 and 8 cells a tile -- what wears a heap's edge away into billows; a 1.
	constexpr uint32_t kCloudDetailSide = 32;
	std::vector<uint8_t> cloudDetail();
	// 512^2: r where there is cloud (a broad Perlin-Worley: groups of heaps with sky between), g what kind it is (low and
	// flat to tall), b a second, finer pattern of cover; a 1.
	constexpr uint32_t kCloudWeatherSide = 512;
	std::vector<uint8_t> cloudWeather();

	// The cloud layer the sky, the light and the water read (sfe_sky.glsl, kSfeCloudTile metres a tile), 2048^2:
	//   r  where the clouds are: octaves of value noise, flattened so the value is the share of sky it covers (the
	//      scene's coverage is a threshold on it);
	//   g  the lumps they are piled from: three scales of Worley domes, 0..1;
	//   b  a finer curl over the lumps, for the edges;
	//   a  the billows' solid: 128 slices of a wrapping 126^3 volume of round lumps, each with a texel of its far side
	//      round it, 16 to a row from the top left (sfeBillow); 1 past them.
	constexpr uint32_t kCloudLayerSide = 2048;
	std::vector<uint8_t> cloudLayer();

	// The water's fine ripple (water.fs, 4 m a tile), 512^2: the slope of a sum of small waves running every way, from
	// half a metre to 3 cm long, each a whole number of times across the tile. rg the slope in x and z over -1..1 (as
	// 0..1), the 99.5th percentile of either at 1; b and a 1.
	constexpr uint32_t kWaterRippleSide = 512;
	std::vector<uint8_t> waterRipple();

	// A repeating 2D texture of `side` x `side` texels `make` makes, trilinear and anisotropic, with its whole mip chain;
	// made once for the process as it is first asked for under `name`, and again with each device. Any thread.
	::AssetsModule::Texture& texture2D(const char* name, uint32_t side, std::vector<uint8_t> (*make)());
}
