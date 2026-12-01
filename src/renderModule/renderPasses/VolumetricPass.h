#pragma once
#include <vector>
#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	class VolumetricPass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		struct Params {
			float viewX = 0.f, viewY = 0.f, viewZ = 0.f;
			float density = 0.022f;
			float lightX = 0.f, lightY = -1.f, lightZ = 0.f;
			float anisotropy = 0.68f;
			float colorX = 1.f, colorY = 0.96f, colorZ = 0.88f;
			float intensity = 2.4f;
			float resX = 1.f, resY = 1.f;
			int cascadeCount = 4;
			float maxDistance = 70.f;
			float cloudCoverage = 0.f;
			int firstCascade = 0; // the first the sun is looked up in: the first that holds every caster (CsmFrame::firstWhole)
		};

		Params mParams;
		Held<TextureHandle> mMarchTex;
		Held<FramebufferHandle> mMarchFbo;
		// The march's blocks put back together (volumetric_blur.fs), for the apply to read.
		Held<TextureHandle> mBlurTex;
		Held<FramebufferHandle> mBlurFbo;
		Held<PipelineHandle> mBlurPipeline;
		Held<DescriptorSetLayoutHandle> mBlurLayout;
		Held<DescriptorSetHandle> mBlurSet;
		// The haze is laid over the picture where it is (volumetric_apply.fs, blended): read only at its own pixel, it was
		// copied whole into a picture of the pass's own for that.
		Held<RenderPassHandle> mOverPass;
		FinalDepthTargets mTargets;
		Held<SamplerHandle> mNearest;
		Held<PipelineHandle> mMarchPipeline;
		Held<PipelineHandle> mApplyPipeline;
		Held<RenderPassHandle> mRenderPass;
		Held<DescriptorSetLayoutHandle> mMarchLayout;
		Held<DescriptorSetHandle> mMarchSet;
		Held<DescriptorSetLayoutHandle> mApplyLayout;
		Held<DescriptorSetHandle> mApplySet;
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
