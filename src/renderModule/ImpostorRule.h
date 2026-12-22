#pragma once

#include <cmath>
#include <cstdint>

// A shape's impostor as the GPU takes it (bin/shaders/sfe_impostor.glsl): which way each of its frames looks, the frames a
// direction falls between and how much of each, and how far it strays from the shape -- in C++, the very text the GPU
// reads, so the two cannot part.
namespace SFE::Render::ImpostorRule {
#pragma push_macro("min")
#pragma push_macro("max")
#undef min
#undef max
	using uint = std::uint32_t;
	inline float abs(const float v) { return std::fabs(v); }
	inline float min(const float a, const float b) { return a < b ? a : b; }
	inline float max(const float a, const float b) { return a < b ? b : a; }
	inline float sqrt(const float v) { return std::sqrt(v); }
	inline float sin(const float v) { return std::sin(v); }
	inline float floor(const float v) { return std::floor(v); }

#define SFE_IMPOSTOR_FN inline
#define SFE_IMPOSTOR_OUT_FLOAT float&
#define SFE_IMPOSTOR_OUT_UINT uint&
#include "../../bin/shaders/sfe_impostor.glsl"
#undef SFE_IMPOSTOR_OUT_UINT
#undef SFE_IMPOSTOR_OUT_FLOAT
#undef SFE_IMPOSTOR_FN
#pragma pop_macro("max")
#pragma pop_macro("min")
}
