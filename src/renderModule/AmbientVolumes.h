#pragma once

#include <algorithm>
#include <array>
#include "mathModule/Forward.h"
#include "mathModule/MatrixOperations.h"

namespace SFE::Render {
	// Six inward half-spaces in local space. Mirrors deferred_shading.fs (std140).
	struct AmbientVolume {
		Math::Mat4 toLocal{ 1.f };
		Math::Vec4 planes[6]{};
		Math::Vec4 attenuation{ 1.f, 0.01f, 0.f, 0.f }; // transmission, fade width

		float weight(const Math::Vec3& world) const {
			const auto p = toLocal * Math::Vec4{ world, 1.f };
			const float width = (std::max)(attenuation.y, 1.e-5f);
			float depth = width;
			for (const auto& plane : planes) {
				depth = (std::min)(depth, plane.x*p.x + plane.y*p.y + plane.z*p.z + plane.w);
			}
			const float t = (std::max)(0.f, depth / width);
			return t*t*(3.f - 2.f*t);
		}
	};
	static_assert(sizeof(AmbientVolume) == 176);

	struct AmbientVolumes {
		std::array<AmbientVolume, 4> volumes{};
		size_t count = 0;
		float eyeAdaptation = 0.5f;

		bool add(const AmbientVolume& volume) {
			if (count >= volumes.size()) {
				return false;
			}
			volumes[count++] = volume;
			return true;
		}
		float transmission(const Math::Vec3& world) const {
			float result = 1.f;
			for (size_t i = 0; i < count; ++i) {
				const auto& v = volumes[i];
				result = (std::min)(result, 1.f + (v.attenuation.x - 1.f) * v.weight(world));
			}
			return result;
		}
	};
}
