#pragma once

#include <cmath>
#include <cstdint>

// How a voxel of a far representation is seen and which of a copy's voxel levels a view draws (bin/shaders/sfe_voxel.glsl),
// in C++: the very text the GPU reads, so the two cannot part.
namespace SFE::Render::VoxelRule {
	using uint = std::uint32_t;
	inline float abs(const float v) { return std::fabs(v); }
	inline float min(const float a, const float b) { return a < b ? a : b; }
	inline float max(const float a, const float b) { return a < b ? b : a; }
	inline float exp(const float v) { return std::exp(v); }
	inline float log(const float v) { return std::log(v); }
	inline float sqrt(const float v) { return std::sqrt(v); }

#define SFE_VOXEL_FN inline
#include "../../bin/shaders/sfe_voxel.glsl"
#undef SFE_VOXEL_FN
}
