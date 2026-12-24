#pragma once

#include <cmath>
#include <cstdint>

#include "PortableMath.h"

// The noise of the shaders (sfe.glsl) as the CPU works it out, for what has to come out alike in both: the ground a wheel
// sinks into where the shader draws a puddle, a texture made here that a shader reads for its own noise. Bit for bit where
// the integer part is concerned. A change here goes with the same one in sfe.glsl.
namespace SFE::Math::ShaderNoise {
	// sfeCellHash: a lattice cell's number.
	inline uint32_t cellHash(const int x, const int y) {
		const uint32_t vx = static_cast<uint32_t>(x) * 1664525u;
		const uint32_t vy = static_cast<uint32_t>(y) * 1013904223u;
		uint32_t h = vx ^ (vy * 747796405u) ^ 2891336453u;
		h ^= h >> 16u;
		h *= 2246822519u;
		h ^= h >> 13u;
		h *= 3266489917u;
		h ^= h >> 16u;
		return h;
	}

	// That as the value the noise has at the cell's corner, in [0, 1).
	inline float cornerValue(const int x, const int y) {
		return static_cast<float>(cellHash(x, y) >> 8u) / 16777216.f;
	}

	// sfeValueNoise: 0 to 1, eased between the corners.
	inline float valueNoise(const float x, const float y) {
		const float cx = std::floor(x);
		const float cy = std::floor(y);
		const auto quintic = [](const float f) { return f * f * f * (f * (f * 6.f - 15.f) + 10.f); };
		const float fx = quintic(x - cx);
		const float fy = quintic(y - cy);
		const int ix = static_cast<int>(cx);
		const int iy = static_cast<int>(cy);
		return Portable::lerp(Portable::lerp(cornerValue(ix, iy), cornerValue(ix + 1, iy), fx),
			Portable::lerp(cornerValue(ix, iy + 1), cornerValue(ix + 1, iy + 1), fx), fy);
	}

	// sfeFbm: `octaves` of it, each half as strong and twice as fine as the one before, turned so the lattices do not line up.
	inline float fbm(float x, float y, const int octaves) {
		float sum = 0.f;
		float amp = 0.5f;
		float norm = 0.f;
		for (int i = 0; i < octaves; ++i) {
			sum += valueNoise(x, y) * amp;
			norm += amp;
			const float nx = 1.6f * x - 1.2f * y + 3.1f;
			const float ny = 1.2f * x + 1.6f * y + 7.7f;
			x = nx;
			y = ny;
			amp *= 0.5f;
		}
		return sum / norm;
	}

	// sfeHash12: a point's own number in [0, 1), alike within 1/256.
	inline float hash12(const float x, const float y) {
		uint32_t vx = static_cast<uint32_t>(static_cast<int32_t>(std::floor(x * 256.f)));
		uint32_t vy = static_cast<uint32_t>(static_cast<int32_t>(std::floor(y * 256.f)));
		vx = vx * 1664525u + 1013904223u;
		vy = vy * 1664525u + 1013904223u;
		vx += vy * 1664525u;
		vy += vx * 1664525u;
		vx ^= vx >> 16u;
		vy ^= vy >> 16u;
		vx += vy * 1664525u;
		vy += vx * 1664525u;
		vx ^= vx >> 16u;
		return static_cast<float>(vx >> 8u) / 16777216.f;
	}
}
