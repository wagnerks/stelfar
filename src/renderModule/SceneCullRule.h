#pragma once

#include <cmath>
#include <cstdint>

// The rule of which of the scene's copies a view takes and which cells of the scene's tree it walks into (SceneTree), for the
// walk on the CPU: the very text of shaders/sfe_scene_cull.glsl compiled as C++, so the GPU's walk and the CPU's cannot part.
namespace SFE::Render::SceneCullRule {
	using uint = std::uint32_t;
	inline float abs(const float v) { return std::fabs(v); }
	inline float sqrt(const float v) { return std::sqrt(v); }
	inline float max(const float a, const float b) { return a > b ? a : b; }
#define SFE_SCENE_FN inline
#include "../../bin/shaders/sfe_scene_cull.glsl"
#undef SFE_SCENE_FN
}
