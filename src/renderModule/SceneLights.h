#pragma once

#include <vector>

#include "ecss/Fwd.h"
#include "mathModule/Forward.h"
#include "renderModule/GpuShared.h"

namespace SFE::SystemsModule {
	struct RenderData;
}

// The scene's directional lights (docs/primitives.md, Lights): every entity with a DIRECTIONAL LightSourceComponent and a
// transform, shining along the transform's forward. The brightest of those that cast shadows is the key light: it casts
// the cascaded shadows (CascadedShadowPass), and what lights a medium, a particle or a puff by one light alone takes it.
// One without shadows (a flash) is never the key, however bright: it lights as the lamps do, in no shadow.
namespace SFE::Render {
	struct DirectionalLight {
		Math::Vec3 toLight;    // unit, from the scene towards the light
		Math::Vec3 radiance;   // its colour times its intensity times the settings' gain
		Math::Vec3 rotation;   // its transform's, degrees: the cascades are turned as it is
		float shadowStrength = 1.f;
		bool castsShadows = true;
		ecss::EntityId id = ecss::INVALID_ID;
	};

	// The lights of the scene now, the key first, then the rest brightest first. Main thread: RenderSystem keeps them in
	// RenderData::directional.
	std::vector<DirectionalLight> gatherDirectionalLights(float gain);

	// The lights beside the key one, as every pass lit by them has them: SfePointLight, written once in
	// sfe_point_light.glsl.
#include "../../bin/shaders/sfe_point_light.glsl"
	// Into `out`, render thread: the point lights and spots this frame lights (PointShadowFrame, nearest first), then the
	// directional lights past the key one, as far as kSfePointLights holds; how many.
	int sceneLights(const SystemsModule::RenderData& renderData, SfePointLight (&out)[kSfePointLights]);

	// What a shader reads of the lights and the environment for one light alone: SfeLightParams, written once in
	// sfe_environment.glsl with the environment pass's block.
#include "../../bin/shaders/sfe_environment.glsl"
	// Render thread (the environment's map is the device's).
	SfeLightParams lightParams(const SystemsModule::RenderData& renderData);
}
