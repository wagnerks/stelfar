#pragma once

#include <algorithm>
#include <array>
#include "mathModule/Forward.h"
#include "mathModule/MatrixOperations.h"
#include "renderModule/GpuShared.h"

namespace SFE::Render {
	// A shelter's enclosure as the lighting reads it: SfeAmbientVolume (sfe_ambient_volume.glsl).
#include "../../bin/shaders/sfe_ambient_volume.glsl"

	// How far inside `volume` the point `world` is, 0 at its faces to 1 a fade's width in.
	inline float ambientWeight(const SfeAmbientVolume& volume, const Math::Vec3& world) {
		const auto p = volume.toLocal * Math::Vec4{ world, 1.f };
		const float width = (std::max)(volume.attenuation.y, 1.e-5f);
		float depth = width;
		for (const auto& plane : volume.planes) {
			depth = (std::min)(depth, plane.x*p.x + plane.y*p.y + plane.z*p.z + plane.w);
		}
		const float t = (std::max)(0.f, depth / width);
		return t*t*(3.f - 2.f*t);
	}

	struct AmbientVolumes {
		std::array<SfeAmbientVolume, kSfeAmbientVolumes> volumes{};
		size_t count = 0;
		float eyeAdaptation = 0.5f;

		bool add(const SfeAmbientVolume& volume) {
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
				result = (std::min)(result, 1.f + (v.attenuation.x - 1.f) * ambientWeight(v, world));
			}
			return result;
		}
	};
}
