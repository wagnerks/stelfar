#pragma once

#include <vector>

#include "ecss/Fwd.h"
#include "mathModule/Forward.h"
#include "renderModule/GpuShared.h"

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

	// What a shader reads of the lights and the environment for one light alone: SfeLightParams, written once in
	// sfe_environment.glsl with the environment pass's block.
#include "../../bin/shaders/sfe_environment.glsl"
	// Render thread (the environment's map is the device's).
	SfeLightParams lightParams(const SystemsModule::RenderData& renderData);
}
