#pragma once

#include "Angles.h"
#include "Forward.h"
#include "MatrixOperations.h"
#include "MatrixOperators.h"
#include "Quaternion.h"
#include "Utils.h"
#include "PortableMath.h"

// Turns: about an axis through a point (a door on its hinge, a wheel on its axle), and about the up axis, which way a
// thing standing on the ground faces. `yaw` is radians: 0 faces +z, and `yaw` on from it (sin, 0, cos).
namespace SFE::Math {
	// Turned `angle` about `axis` (a unit way) through `at`.
	inline Mat4 turnedRound(const Vec3& at, const Vec3& axis, const float angle) {
		return translate(Mat4{ 1.f }, at) * Quaternion<float>::fromAxisAngle(axis, angle).toMat4() * translate(Mat4{ 1.f }, at * -1.f);
	}
	// The turn of a thing upright, facing `yaw`.
	inline Quaternion<float> uprightTurn(const float yaw) {
		return Quaternion<float>::fromAxisAngle({ 0.f, 1.f, 0.f }, yaw);
	}
	// The frame of a thing that stands upright at `at`, facing `yaw`.
	inline Mat4 uprightAt(const Vec3& at, const float yaw) {
		return translate(Mat4{ 1.f }, at) * uprightTurn(yaw).toMat4();
	}
	// The way it faces, along the ground.
	inline Vec3 wayAt(const float yaw) {
		return { Portable::sin(yaw), 0.f, Portable::cos(yaw) };
	}
	// A way told in its space (z ahead, y up), as it goes in the world.
	inline Vec3 turnedUpright(const Vec3& v, const float yaw) {
		const float s = Portable::sin(yaw);
		const float c = Portable::cos(yaw);
		return { c * v.x + s * v.z, v.y, c * v.z - s * v.x };
	}
}
