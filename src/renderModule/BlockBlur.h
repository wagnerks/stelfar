#pragma once

#include <vector>

#include "rhi/RenderHardwareInterface.h"
#include "renderModule/Held.h"

namespace SFE::Render {
	// The blur after a pass whose pattern each texel of a 4x4 block takes its own sixteenth of (sfeBlockNoise), by a
	// compute shader (block_blur.cs): it averages exactly one block back together, weighing each tap by how far it lies
	// off the centre's plane, and keeps leaves and the rest apart. Into a texture made with TextureUsage::Storage, of the
	// input's size, RG16F: the value and how far its texel's surface is from the eye along the view, negative on a leaf, 0
	// where nothing was drawn. SSAOPass and SunShadowPass each hold one.
	class BlockBlur {
	public:
		// Mirrors block_blur.cs's push block.
		struct Params {
			float tolPerMetre = 0.f; // a tap counts for little past this many metres a metre from the eye off the centre's plane
			float tolBase = 0.f;     // and this many more
			float skyValue = 0.f;    // where nothing was drawn
			int scale = 1;           // a texel of the input stands for the full-size pixel at this many times its place
		};
		// What it reads and where it writes. The depth and the material are the full-size picture's.
		struct Inputs {
			DescriptorImageInfo source;
			DescriptorImageInfo depth;
			DescriptorImageInfo material;
			BufferHandle camera; // the shared matrices
			TextureHandle target;
		};

		// A set for each of `slots` frame slots.
		void init(uint32_t slots);
		// `in.source` blurred into `in.target`, `width` x `height` texels, with the set of `slot` (written again when what it
		// reads is not what it read before).
		void blur(CommandListHandle cmd, uint32_t slot, const Inputs& in, const Params& params, uint32_t width, uint32_t height);

	private:
		struct Slot {
			Held<DescriptorSetHandle> set;
			Inputs bound;
		};
		Held<DescriptorSetLayoutHandle> mLayout;
		Held<ShaderModuleHandle> mShader;
		Held<PipelineHandle> mPipeline;
		std::vector<Slot> mSlots;
	};
}
