#pragma once

#include <optional>
#include <cmath>
#include "mathModule/Forward.h"
#include "mathModule/Quaternion.h"

namespace SFE::ComponentsModule {
	// Directional environment for rendering. An application may supply this snapshot
	// instead of attaching the component to a scene entity.
	struct EnvironmentComponent {
		float elevation = 45.f;
		float azimuth = 0.f;
		float ambientDesaturation = 0.f;
		float ambientGain = 1.f;
		float directTransmission = 1.f;
		float exposureScale = 1.f;
		float mist = 0.f;
		float mistHeight = 1.f;
		float haze = 0.f;
		float hour = 12.f;
		Math::Vec3 groundAlbedo{ 0.2f, 0.2f, 0.2f };
		struct Light {
			Math::Vec3 rotation;
			Math::Vec3 color;
		};
		std::optional<Light> secondary;
		float shadowStrength = 1.f;
		Math::Vec3 sunRotation() const { return { -elevation, azimuth, 0.f }; }
		Math::Vec3 toSun() const {
			const auto m = Math::Quaternion<float>::fromEulerDegrees(sunRotation()).toMat4();
			return Math::normalize(Math::Vec3{ m[2][0], m[2][1], m[2][2] });
		}
	};
}
