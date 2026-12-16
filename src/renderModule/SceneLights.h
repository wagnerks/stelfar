#pragma once

#include <vector>

#include "ecss/Fwd.h"
#include "mathModule/Forward.h"

namespace SFE::SystemsModule {
	struct RenderData;
}

// The scene's directional lights (docs/primitives.md, Lights): every entity with a DIRECTIONAL LightSourceComponent and a
// transform, shining along the transform's forward. The brightest is the key light: it casts the cascaded shadows
// (CascadedShadowPass), and what lights a medium, a particle or a puff by one light alone takes it.
namespace SFE::Render {
	struct DirectionalLight {
		Math::Vec3 toLight;    // unit, from the scene towards the light
		Math::Vec3 radiance;   // its colour times its intensity times the settings' gain
		Math::Vec3 rotation;   // its transform's, degrees: the cascades are turned as it is
		float shadowStrength = 1.f;
		bool castsShadows = true;
		ecss::EntityId id = ecss::INVALID_ID;
	};

	// The lights of the scene now, brightest first. Main thread: RenderSystem keeps them in RenderData::directional.
	std::vector<DirectionalLight> gatherDirectionalLights(float gain);

	// What a shader reads of the lights and the environment for one light alone (SFE_LIGHT_PARAMS in
	// sfe_environment.glsl). std140.
	struct LightParams {
		Math::Mat4 invViewProj; // the inverse of the projection by the camera's turn alone: a direction from the eye
		float toKey[4]{ 0.f, 1.f, 0.f, 0.f }; // xyz towards the key light, w 1 if there is one
		float keyRadiance[4]{};               // rgb, w the animation clock, seconds, wrapped as the wind's
		float eye[4]{};                       // xyz the camera, w 1 if there is an environment
		float ambient[4]{};                   // rgb the environment's mean radiance over the upper half, times the gain
	};
	// Render thread (the environment's map is the device's).
	LightParams lightParams(const SystemsModule::RenderData& renderData);
}
