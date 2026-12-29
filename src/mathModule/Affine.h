#pragma once

#include <cassert>

#include "mathModule/Forward.h"
#include "mathModule/Matrix.h"

namespace SFE::Math {
	// Where a thing stands, for keeping a great many of them: a matrix without its last row, which is 0 0 0 1 for anything
	// moved, turned and scaled. The matrix it gives back is the one it was made of, to the bit.
	struct Affine {
		Vec3 axes[3]{ { 1.f, 0.f, 0.f }, { 0.f, 1.f, 0.f }, { 0.f, 0.f, 1.f } };
		Vec3 at{ 0.f, 0.f, 0.f };

		static Affine of(const Mat4& m) {
			assert(m[0][3] == 0.f && m[1][3] == 0.f && m[2][3] == 0.f && m[3][3] == 1.f);
			return { { { m[0][0], m[0][1], m[0][2] }, { m[1][0], m[1][1], m[1][2] }, { m[2][0], m[2][1], m[2][2] } }, { m[3][0], m[3][1], m[3][2] } };
		}
		Mat4 matrix() const {
			Mat4 m{ 1.f };
			m[0] = { axes[0].x, axes[0].y, axes[0].z, 0.f };
			m[1] = { axes[1].x, axes[1].y, axes[1].z, 0.f };
			m[2] = { axes[2].x, axes[2].y, axes[2].z, 0.f };
			m[3] = { at.x, at.y, at.z, 1.f };
			return m;
		}
	};
	static_assert(sizeof(Affine) == 12 * sizeof(float));
}
