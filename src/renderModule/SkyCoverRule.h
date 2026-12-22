#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <functional>

// How much of the sky's light reaches a point past what stands over it, by the lighting's rule (deferred_shading.fs):
// the very text of shaders/sfe_sky_cover.glsl compiled as C++, so the two cannot part, for the tests that hold the rule to
// what a sky does. sfeSkyCoverOpen(point, normal, lift) reads the map through `mapOpen`, which its caller sets: the share
// of the map round (x, z) whose top is no higher than y.
namespace SFE::Render::SkyCoverRule {
#pragma push_macro("max")
#pragma push_macro("min")
#undef max
#undef min
	using uint = std::uint32_t;
	using std::cos;
	using std::max;
	using std::min;
	using std::sin;
	using std::sqrt;
	// The map the rule reads; one a thread, so tests on two threads do not read each other's.
	inline thread_local std::function<float(float, float, float)> mapOpen;
#define SFE_SKY_COVER_FN inline
#define SFE_SKY_COVER_OPEN(x, y, z) mapOpen(x, y, z)
#include "../../bin/shaders/sfe_sky_cover.glsl"
#undef SFE_SKY_COVER_OPEN
#undef SFE_SKY_COVER_FN
#pragma pop_macro("min")
#pragma pop_macro("max")
}
