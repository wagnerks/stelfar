#pragma once

#include <optional>

#include "componentsModule/EnvironmentComponent.h"
#include "componentsModule/VectorFieldComponent.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::SystemsModule {
	struct RenderData;
}

// The atmosphere of shaders/sfe_sky.glsl on the CPU, for what is computed once instead of per pixel: the
// ambient light baked from the sky and the colour of the sunlight. Keep the constants in step with the shader.
namespace SFE::Render::Atmosphere {
	using Environment = ComponentsModule::EnvironmentComponent;

	// Install at startup before the first frame or lighting bake. sample runs on the
	// world thread, shade and transmission must also be safe on bake workers.
	struct EnvironmentModel {
		std::optional<ComponentsModule::VectorFieldComponent> (*field)() = nullptr;
		std::optional<Environment> (*sample)(float hourOverride) = nullptr;
		Math::Vec3 (*shade)(const Math::Vec3& dir, const Math::Vec3& light) = nullptr;
		Math::Vec3 (*transmission)(const Math::Vec3& light) = nullptr;
		float brightness = 1.f;
	};
	void setEnvironmentModel(const EnvironmentModel& model);
	float brightness();

	// Sky radiance along dir for a sun of unit intensity towards toSun.
	Math::Vec3 radiance(const Math::Vec3& dir, const Math::Vec3& toSun);
	// The fraction of sunlight left after crossing the atmosphere towards toSun.
	Math::Vec3 sunTransmittance(const Math::Vec3& toSun);

	// radiance() over every direction above the horizon for the scene's sun, so a shader looks the sky up instead of
	// marching it for every pixel: u the azimuth, atan2(z, x) / 2pi + 0.5, v the square root of the direction's
	// height. sfeSkyRadiance in sfe_sky.glsl reads it. Baked again, a few times a second at most, when the sun
	// moves. Render thread.
	struct SkyTexture {
		TextureHandle texture;
		SamplerHandle sampler;
	};
	SkyTexture skyTexture();
	// Whether a sky made for the sun `bakedFor` is another than one made for `toSun`, and the light from it: the sun moved by
	// more than a degree between them. A sun going along its path at a day of a few minutes or longer moves less between
	// two bakes (the sky a few times a second, its light in under one); the hour set moves it more.
	bool sunMoved(const Math::Vec3& bakedFor, const Math::Vec3& toSun);
	// Mirrors SFE_SKY_PARAMS in sfe_sky.glsl. std140.
	struct SkyParams {
		Math::Mat4 invViewProj;
		float toSun[4]{ 0.f, 1.f, 0.f, 0.f };
		float sunColor[4]{};
		float cameraPos[4]{};
		float wind[4]{}; // xz the direction the wind blows along, y its strength
	};
	// False when the scene has no sky.
	bool skyParams(const SystemsModule::RenderData& renderData, SkyParams& out);
	// The scene's sky, if it has one.
	// With `withSettings` the time of day from the graphics settings places its sun, when they set one.
	// On a thread the world is closed to (WorldGuard: the device's, recording a frame), the sky and the wind as the frame
	// took them (takeFrame).
	std::optional<ComponentsModule::EnvironmentComponent> sceneSky(bool withSettings = true);
	// Uniform field, optionally with the graphics magnitude override.
	std::optional<ComponentsModule::VectorFieldComponent> sceneField(bool withSettings = true);
	// The scene's sky and wind as the frame being recorded reads them, taken on the main thread when the frame's
	// update is over (RenderSystem).
	void takeFrame();
}
