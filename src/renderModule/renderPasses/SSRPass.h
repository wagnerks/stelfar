#pragma once
#include <vector>
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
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
		FrameSets mSets;
		Held<RenderPassHandle> mOverPass;
		FinalDepthTargets mTargets;
		Held<PipelineHandle> mApplyPipeline;
		Held<DescriptorSetLayoutHandle> mApplyLayout;
		FrameSets mApplySets;
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
