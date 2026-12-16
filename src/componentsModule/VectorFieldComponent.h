#pragma once
#include <cmath>
#include "mathModule/Forward.h"

namespace SFE::ComponentsModule {
	// Uniform world-space vector field. Keep direction when strength is zero so
	// a magnitude override and animated materials retain a stable orientation.
	struct VectorFieldComponent {
		Math::Vec3 direction{ 1.f, 0.f, 0.f };
		float strength = 0.f;

		Math::Vec3 value() const {
			const auto& d = direction;
			const float length = std::sqrt(d.x*d.x + d.y*d.y + d.z*d.z);
			return length > 1.e-6f ? d * (strength / length) : Math::Vec3{};
		}
		Math::Vec2 horizontalDirection() const {
			const float length = std::hypot(direction.x, direction.z);
			return length > 1.e-6f ? Math::Vec2{ direction.x / length, direction.z / length } : Math::Vec2{ 1.f, 0.f };
		}
		Math::Vec2 horizontal() const {
			const auto v = value();
			return { v.x, v.z };
		}
	};
}
