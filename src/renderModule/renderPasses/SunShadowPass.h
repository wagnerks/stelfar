#pragma once

#include <vector>

#include "rhi/RenderHardwareInterface.h"
#include "renderModule/BlockBlur.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The sun's shadow over what is drawn, for the lighting to read (deferred_shading.fs): looked up at every pixel with
	// the filter's disk turned by the pixel's place in a 4x4 block (sun_shadow.fs), then averaged over exactly one block
	// (BlockBlur, block_blur.cs), the same every frame. The water still looks its own up (water.fs).
	class SunShadowPass : public RenderPass {
	public:
		// The blurred shadow on the frame blackboard: R8 at the size the picture is drawn at, 0 lit, 1 in shadow.
		static constexpr const char* kMask = "sunShadow.mask";
		// Tuned by eye: the samples of the filter's disk at each pixel (4..16; a block has sixteen times as many); metres
		// off the centre's plane, a metre from the eye, past which a texel counts for little in the blur; the contact
		// shadow's walk toward the sun, metres, and how thick what it meets is taken to be (sun_shadow.fs); the filter's
		// least radius, texels; metres of foliage over which the sun dies in it, 0 a leaf shadowed or not as anything else
		// (sfe_sun_shadow.glsl).
		struct Settings {
			float samples;
			float tolerance;
			float contactLength;
			float contactThickness;
			float leastTexels;
			float foliageThrough;
		};
		static Settings settings;

		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		// sun_shadow.fs's block; std140, padded to whole vec4s. The tolerance is the blur's (BlockBlur).
		struct PassParams {
			float tolerance = 0.f;
			float contactLength = 0.f;
			float contactThickness = 0.f;
			float leastTexels = 0.f;
			float foliageThrough = 0.f;
			float pad[3]{};
		};
		// One set of each per frame slot: the G-buffer they read alternates with the slot (SSAOPass). Each keeps what it
		// was last written with.
		struct Slot {
			Held<DescriptorSetHandle> maskSet;
			TextureHandle depth;
			TextureHandle normal;
			TextureHandle material;
			TextureHandle csmDepth;
			BufferHandle camera;
			BufferHandle shadows;
			BufferHandle matrices;
			BufferHandle params;
		};
		std::vector<Slot> mSlots;

		Held<DescriptorSetLayoutHandle> mMaskSetLayout;
		Held<RenderPassHandle> mMaskPass;
		// The blurred target cleared to lit, where there is no sun.
		Held<RenderPassHandle> mBlurPass;
		Held<PipelineHandle> mMaskPipeline;
		BlockBlur mBlur;

		Held<TextureHandle> mMask;
		Held<FramebufferHandle> mMaskFbo;
		Held<TextureHandle> mBlurred;
		Held<FramebufferHandle> mBlurredFbo;
		Held<SamplerHandle> mSampler;
	};
}
