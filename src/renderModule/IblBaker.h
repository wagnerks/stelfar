#pragma once
#include <optional>
#include <vector>

#include "renderModule/Environment.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/Held.h"

namespace SFE::Render {
	// Held: they go with whoever holds them.
	struct IblMaps {
		Held<TextureHandle> irradiance;
		Held<TextureHandle> prefilter;
		Held<TextureHandle> brdfLut;
		Held<SamplerHandle> irradianceSampler;
		Held<SamplerHandle> prefilterSampler;
		Held<SamplerHandle> lutSampler;
		int size = 0; // the reflections' cube's side
	};

	// What the maps hold: the irradiance cube's faces, the prefiltered cube's by mip, and the BRDF table.
	struct IblTexels {
		std::vector<float> irradiance;
		std::vector<std::vector<float>> prefilter;
		std::vector<float> brdfLut;
		int size = 0; // the reflections' cube's side, its largest mip's
	};
	// Worked out on any thread from the environment's bake times `gain` (none: a studio's light), most of what a bake costs.
	// The irradiance is what a white matte surface gives off in that light -- under an even one as bright as the light
	// itself -- times `matte`.
	IblTexels computeIbl(const Environment::Baked* environment, float gain, float matte = 1.f);
	// On the render thread: into `maps`, made the first time and written over after.
	void uploadIbl(RenderHardwareInterface* rhi, const IblTexels& texels, IblMaps& maps);
}
