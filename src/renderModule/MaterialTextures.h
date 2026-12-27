#pragma once

#include <unordered_map>
#include <vector>

#include "componentsModule/MaterialComponent.h"
#include "renderModule/Held.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The layout of a material's texture set: a combined image sampler a slot, DIFFUSE..FUR, fragment stage (a relief's heights the tessellation's too, a fur's length the vertex's); the one
	// every pass drawing materials makes, so materialTextureWrites' bindings are all its own.
	DescriptorSetLayoutDesc materialTextureLayout();

	// The material texture bindings (DIFFUSE..FUR): the engine's default for every slot first,
	// then the material's own textures over them.
	std::vector<WriteDescriptor> materialTextureWrites(DescriptorSetHandle set, const ComponentsModule::Materials& materials);

	// The height map a material without one has: grey, level with the mesh at a relief's mid (0.5) whatever its own.
	TextureHandle defaultHeightTexture();

	// A texel made in code, with the sampler a material's maps are read with (repeating, trilinear, anisotropic): the
	// engine needs no file for what a slot without a map reads. Made as first asked for, from any thread, and made again
	// with each device (Render::DeviceLife); the pointer stays the same.
	struct PlainTexel {
		TextureHandle texture;
		SamplerHandle sampler;
	};
	// White, opaque: all of what it multiplies.
	const PlainTexel* whiteTexel();
	// Nothing at all, all four 0: what is added, where there is none. Read with whiteTexel's sampler.
	TextureHandle clearTexture();
	// A normal map's flat (0.5, 0.5, 1): the surface's own normal.
	const PlainTexel* flatNormalTexel();

	// Whether each of the material's textures is still on the device. One let go of (its model's,
	// AssetsModule::releaseModel) is not: nothing draws with it any more, and a set written with it is not bound again.
	bool texturesLive(const ComponentsModule::Materials& materials);

	// Sets holding one texture at one binding, made once per texture. A missing texture binds white, and so does one
	// let go of.
	class SingleTextureSets {
	public:
		DescriptorSetHandle get(DescriptorSetLayoutHandle layout, uint32_t binding, TextureHandle texture);

	private:
		// Let go of with their holder.
		std::unordered_map<uint32_t, Held<DescriptorSetHandle>> mSets;
	};
}
