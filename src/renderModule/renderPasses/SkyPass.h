#pragma once

#include <vector>

#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The atmosphere behind everything, for a scene with a SkyComponent: drawn on the far plane after lighting, so
	// only the pixels no surface covered take it. Its clouds first, marched through their layer (sfe_clouds.glsl) into
	// a target of their own a few times smaller than the picture (Params "Clouds" / "scale down"), every pixel of it
	// every frame, the sky reading them from there (sky_clouds.fs, atmosphere.fs): the reads close enough together along
	// a ray for a cloud's edge to come out smooth cost too much for every pixel of the picture.
	class SkyPass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		FinalDepthTargets mTargets;
		Held<RenderPassHandle> mRenderPass;
		Held<PipelineHandle> mPipeline;
		Held<DescriptorSetLayoutHandle> mLayout;
		std::vector<Held<DescriptorSetHandle>> mSets; // one per frame slot
		std::vector<Held<ShaderModuleHandle>> mShaders;

		// The clouds' target, how many times smaller than the picture it was made, and what reads it.
		Held<RenderPassHandle> mCloudPass;
		Held<PipelineHandle> mCloudPipeline;
		Held<DescriptorSetLayoutHandle> mCloudLayout;
		std::vector<Held<DescriptorSetHandle>> mCloudSets; // one per frame slot
		Held<TextureHandle> mClouds;
		Held<FramebufferHandle> mCloudFbo;
		int mCloudsDivisor = 0;
		Held<SamplerHandle> mLinear;
		Held<SamplerHandle> mNearest;
	};
}
