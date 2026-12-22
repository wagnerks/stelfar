#pragma once

#include "Forward.h"
#include "MatrixOperators.h"

// What a frame (a matrix that puts a model, a bone, a part where it stands) does with a point and a direction.
namespace SFE::Math {
	// Where the frame stands: its origin.
	inline Vec3 pointOf(const Mat4& frame) {
		return { frame[3].x, frame[3].y, frame[3].z };
	}
	// A point told in the frame, where it is.
	inline Vec3 movedBy(const Mat4& frame, const Vec3& point) {
		return frame * point;
	}
	// A direction told in the frame, which way it goes: turned and scaled, not moved.
	inline Vec3 turnedBy(const Mat4& frame, const Vec3& way) {
		const auto turned = frame * Vec4{ way.x, way.y, way.z, 0.f };
		return { turned.x, turned.y, turned.z };
	}
}
