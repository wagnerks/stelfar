#pragma once

#include <cstdint>
#include <vector>

namespace AssetsModule {
	class Texture;
}

// Procedural noise and slope maps. The engine reads no texture file
// for them. Every one wraps round its tile on every axis, and comes out the same on every run (its own random numbers,
// seeded). RGBA8 texels, x fastest, then y, then z. Made on the engine's workers (Tasks::forEach), well under a second
// for all of them; any thread.
namespace SFE::Render::NoiseTextures {
	// Periodic slope field. The two derivatives map to RG with the 99.5th percentile at full scale.
	// Wavelengths and tile width are in the same units. Frequencies snap to whole cycles per tile.
	std::vector<uint8_t> periodicSlopes(uint32_t side, double width, double shortest, double longest, uint32_t waves, uint32_t seed);

	// A repeating 2D texture of `side` x `side` texels `make` makes, trilinear and anisotropic, with its whole mip chain;
	// made once for the process as it is first asked for under `name`, and again with each device. Any thread.
	::AssetsModule::Texture& texture2D(const char* name, uint32_t side, std::vector<uint8_t> (*make)());
}
