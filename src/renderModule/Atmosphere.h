#pragma once

#include <optional>

#include "componentsModule/SkyComponent.h"
#include "componentsModule/WaterComponent.h"
#include "componentsModule/WindComponent.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::SystemsModule {
	struct RenderData;
}

// The atmosphere of shaders/sfe_sky.glsl on the CPU, for what is computed once instead of per pixel: the
// ambient light baked from the sky and the colour of the sunlight. Keep the constants in step with the shader.
namespace SFE::Render::Atmosphere {
	// How bright the sky is for a sun of unit intensity.
	constexpr float kSkyBrightness = 2.4f;
	// How bright the sky is under a full moon against the same sky at noon, and its colour: everything that reads the
	// sky -- the ambient light, the water, the haze -- then has something to work with at night.
	constexpr float kMoonlight = 0.0016f;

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
	// The cloud layer baked by scripts/cloud_texture.py, repeating; empty until it has loaded.
	SkyTexture cloudTexture();
	// What the sky's clouds are carved from (scripts/cloud_noise.py, sfe_clouds.glsl), each wrapping on every axis, empty
	// until it has loaded: a 128^3 volume of their heaps' shapes (r Perlin-Worley, gba Worley at three sizes), a 32^3
	// one of the billows that wear a heap's edge away (rgb Worley), and a 512^2 map of where over the land they are (r)
	// and of what kind (g, low and flat to tall).
	SkyTexture cloudShape();
	SkyTexture cloudDetail();
	SkyTexture cloudWeather();

	// Mirrors SFE_SKY_PARAMS in sfe_sky.glsl. std140.
	struct SkyParams {
		Math::Mat4 invViewProj;
		float toSun[4]{ 0.f, 1.f, 0.f, 0.f };
		float sunColor[4]{};
		float cameraPos[4]{};
		float wind[4]{}; // xz the direction the wind blows along, y its strength
		// The painted sky's look (sfeCartoonSky), from the Params group "Painted sky" (Atmosphere.cpp, paint), laid out
		// as SFE_SKY_PARAMS says.
		float paint[13][4]{};
		// The clouds' layer, shape, light and march (sfe_clouds.glsl), from the Params group "Clouds" (Atmosphere.cpp,
		// clouds), laid out as SFE_SKY_PARAMS says.
		float clouds[10][4]{};
	};
	// False when the scene has no sky.
	bool skyParams(const SystemsModule::RenderData& renderData, SkyParams& out);
	// The scene's sky, if it has one.
	// With `withSettings` the time of day from the graphics settings places its sun, when they set one.
	// On a thread the world is closed to (WorldGuard: the device's, recording a frame), the sky and the wind as the frame
	// took them (takeFrame).
	std::optional<ComponentsModule::SkyComponent> sceneSky(bool withSettings = true);
	// The scene's wind, if it has one; with `withSettings` its strength from the graphics settings, when they set one.
	std::optional<ComponentsModule::WindComponent> sceneWind(bool withSettings = true);
	// The scene's first water surface with a place: the surface and where it is (its transform's world position). On a
	// thread the world is closed to, as the frame took it (takeFrame).
	struct SceneWater {
		ComponentsModule::WaterComponent water;
		Math::Vec3 at{};
	};
	std::optional<SceneWater> sceneWater();
	// The scene's sky, wind and water as the frame being recorded reads them, taken on the main thread when the frame's
	// update is over (RenderSystem).
	void takeFrame();
}
