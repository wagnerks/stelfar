#pragma once

#include <algorithm>

// From 0 to 1 setting off and coming to rest without a jolt: the cubic 3t^2 - 2t^3 (GLSL's smoothstep).
namespace SFE::Math {
	// `t` of the way: 0 at 0 and under, 1 at 1 and over.
	inline float smooth(float t) {
		t = std::clamp(t, 0.f, 1.f);
		return t * t * (3.f - 2.f * t);
	}
	// 0 where `x` is at `from` or short of it, 1 at `to` or past it; `to` under `from` falls instead of rising. The two
	// must differ.
	inline float smooth(const float from, const float to, const float x) {
		return smooth((x - from) / (to - from));
	}
}
