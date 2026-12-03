#pragma once

#include <algorithm>
#include <cmath>

#include "mathModule/Forward.h"
#include "mathModule/VectorOperations.h"
#include "mathModule/VectorOperators.h"

// How one limb of a plant moves in the wind (Limbs.h): the very text of shaders/sfe_limbs.glsl compiled as C++, so the
// shaders and the tests that try it cannot part.
namespace SFE::Render::LimbRule {
	using vec3 = Math::Vec3;
	using Math::cross;
	using Math::dot;
	using std::abs;
	using std::clamp;
	using std::max;
	using std::cos;
	using std::pow;
	using std::sin;
	using std::sqrt;
	inline float inversesqrt(float x) {
		return 1.0f / std::sqrt(x);
	}
#define SFE_LIMB_FN inline
#include "../../bin/shaders/sfe_limbs.glsl"
#undef SFE_LIMB_FN
}
