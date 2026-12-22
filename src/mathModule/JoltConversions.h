#pragma once

#include <Jolt/Jolt.h>

#include <Jolt/Math/Mat44.h>
#include <Jolt/Math/Quat.h>
#include <Jolt/Math/Real.h>
#include <Jolt/Math/Vec3.h>

#include "mathModule/Forward.h"
#include "mathModule/VectorOperations.h"

// The engine's vectors and turns as the physics' (Jolt), and back. A place is the physics' RVec3, a direction, a velocity or
// an offset its Vec3: the same type while Jolt is built in single precision, not in double.
namespace SFE::Math {
	inline JPH::Vec3 joltOf(const Vec3& v) { return { v.x, v.y, v.z }; }
	inline JPH::Quat joltOf(const Quaternion<float>& q) { return { q.x, q.y, q.z, q.w }; }
	inline JPH::RVec3 joltPointOf(const Vec3& p) { return { p.x, p.y, p.z }; }

	inline Vec3 ofJolt(JPH::Vec3Arg v) { return { v.GetX(), v.GetY(), v.GetZ() }; }
	inline Quaternion<float> ofJolt(JPH::QuatArg q) { return { q.GetW(), q.GetX(), q.GetY(), q.GetZ() }; }
	inline Vec3 ofJoltPoint(JPH::RVec3Arg p) { return { static_cast<float>(p.GetX()), static_cast<float>(p.GetY()), static_cast<float>(p.GetZ()) }; }

	// The turn of a matrix that may scale as well: its columns made unit first.
	inline JPH::Quat joltTurnOf(const Mat4& m) {
		const auto column = [&](const int i) { return JPH::Vec4(joltOf(normalize(Vec3{ m[i].x, m[i].y, m[i].z })), 0.f); };
		return JPH::Mat44(column(0), column(1), column(2), JPH::Vec4(0.f, 0.f, 0.f, 1.f)).GetQuaternion().Normalized();
	}
}
