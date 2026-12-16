#pragma once
#include <vector>
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What ssr.fs is given: SfeSsrBlock.
#include "../../../bin/shaders/sfe_ssr_block.glsl"
	class SSRPass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:

		SfeSsrBlock mParams{};
		// The reflections marched at half size (ssr.fs), then laid over the picture where it is (ssr_apply.fs, blended).
		Held<TextureHandle> mHalf;
		Held<SamplerHandle> mSampler;
		Held<FramebufferHandle> mHalfFbo;
		Held<PipelineHandle> mPipeline;
		Held<RenderPassHandle> mRenderPass;
		Held<DescriptorSetLayoutHandle> mLayout;
		std::vector<Held<DescriptorSetHandle>> mSets; // one per frame slot
		Held<RenderPassHandle> mOverPass;
		FinalDepthTargets mTargets;
		Held<PipelineHandle> mApplyPipeline;
		Held<DescriptorSetLayoutHandle> mApplyLayout;
		std::vector<Held<DescriptorSetHandle>> mApplySets; // one per frame slot
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
