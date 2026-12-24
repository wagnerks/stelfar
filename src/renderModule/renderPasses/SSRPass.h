#pragma once
#include <array>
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
		// The picture blurred by steps for what is rough (ssr.fs's `blurred`): a quarter of its size, then half each time.
		static constexpr size_t kBlurs = 5;
		std::array<Held<TextureHandle>, kBlurs> mBlurred;
		std::array<Held<FramebufferHandle>, kBlurs> mBlurredFbo;
		std::array<FrameSets, kBlurs> mBlurSets;
		Held<PipelineHandle> mBlurPipeline;
		Held<DescriptorSetLayoutHandle> mBlurLayout;
		// The depth by blocks of 2, 4 ... 64 pixels for the march to step over (depth_range.fs, ssr.fs's `depthRanges`).
		static constexpr size_t kRanges = 6;
		std::array<Held<TextureHandle>, kRanges> mRanges;
		std::array<Held<FramebufferHandle>, kRanges> mRangeFbo;
		std::array<FrameSets, kRanges> mRangeSets;
		Held<PipelineHandle> mRangePipeline;
		Held<RenderPassHandle> mRangePass;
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
