#pragma once

#include <cmath>
#include <numbers>

// The numbers of a circle and what turns an angle told in degrees into radians and back, in one place. Angles are radians
// unless a name says degrees.
namespace SFE::Math {
	inline constexpr float kPi = std::numbers::pi_v<float>;
	inline constexpr float kTwoPi = 2.f * kPi;
	// Degrees times this are radians, radians times this degrees.
	inline constexpr float kToRadians = static_cast<float>(std::numbers::pi / 180.0);
	inline constexpr float kToDegrees = static_cast<float>(180.0 / std::numbers::pi);

	// How far `to` is from `from` the short way round, both headings in degrees: -180 to 180.
	inline float degreesBetween(const float from, const float to) {
		return std::remainder(to - from, 360.f);
	}
}
