#pragma once
#include <vector>

#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The rays of what stands over the scene (sfe_sky_cover.glsl) out of what the G-buffer holds, walked for every second
	// pixel each way (every fourth at 4K, sfeHalfSizePixels) into kRays (sky_cover_rays.fs), for the lighting to weigh with each pixel's own normal
	// (deferred_shading.fs, as sfe_sky_cover_rays.glsl weighs them): the walk is the dearest part of the light, and a
	// quarter as many walks find what the pixels round each would find within a few tens of centimetres of where it starts.
	// The pixels none of whose texels starts near enough (a needle's edge before a far crown) walk their own into kOwn:
	// marked first in a depth of the pass's own (sky_cover_mark.fs), then walked where the mark passes the depth test
	// (sky_cover_walk.fs), so they are shaded together in groups of their own, not each holding up those round it. Walked
	// while SkyCoverPass's map is drawn, which it finds by type, as the lighting does; exists while it does (Params "Sky
	// cover"/"strength" above 0).
	class SkyCoverRaysPass : public RenderPass {
	public:
		// Half the picture's size each way, RGBA32UI: texel t the rays out of the pixel 2t, each ray's openness in 6 bits,
		// five rays to a word (sfeSkyCoverQuantum), read with texelFetch. Set only on a frame whose rays were walked.
		static constexpr const char* kRays = "skyCover.rays";
		// The picture's size, R16F: the share of the sky's light a pixel that walked its own rays found, weighed by its own
		// facing; -1 at every other pixel. Set with kRays.
		static constexpr const char* kOwn = "skyCover.own";

		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		struct Slot {
			Held<DescriptorSetHandle> set;
			TextureHandle depth{};
			TextureHandle normal{};
			TextureHandle map{};
			BufferHandle camera{};
		};

		Held<TextureHandle> mRays;
		Held<FramebufferHandle> mFbo;
		Held<RenderPassHandle> mPass;
		Held<SamplerHandle> mNearest;
		Held<DescriptorSetLayoutHandle> mLayout;
		Held<PipelineHandle> mPipeline;
		// The own walk's target, the depth that marks where it walks, and what marks and walks.
		Held<TextureHandle> mOwn;
		Held<TextureHandle> mOwnDepth;
		Held<FramebufferHandle> mOwnFbo;
		Held<RenderPassHandle> mOwnPass;
		Held<PipelineHandle> mMark;
		Held<PipelineHandle> mWalk;
		std::vector<Held<ShaderModuleHandle>> mShaders;
		PerFrame<Slot> mSlots;
	};
}
