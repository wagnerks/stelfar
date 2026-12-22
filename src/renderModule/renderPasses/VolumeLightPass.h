#pragma once
#include <vector>
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/Media.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What volumetric.fs is given: SfeVolumetricBlock.
#include "../../../bin/shaders/sfe_volumetric_block.glsl"
	class VolumeLightPass : public RenderPass {
	public:
		static constexpr const char* kLight = "media.light";
		void gather(SystemsModule::RenderData& data) override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:

		SfeVolumetricBlock mParams{};
		std::vector<SfeMedium> mMedia;
		Held<TextureHandle> mMarchTex;
		Held<FramebufferHandle> mMarchFbo;
		// The march's blocks put back together (volumetric_blur.fs), for the apply to read.
		Held<TextureHandle> mBlurTex;
		Held<FramebufferHandle> mBlurFbo;
		Held<PipelineHandle> mBlurPipeline;
		Held<DescriptorSetLayoutHandle> mBlurLayout;
		Held<DescriptorSetHandle> mBlurSet;
		Held<SamplerHandle> mNearest;
		Held<PipelineHandle> mMarchPipeline;
		Held<RenderPassHandle> mRenderPass;
		Held<DescriptorSetLayoutHandle> mMarchLayout;
		Held<DescriptorSetHandle> mMarchSet;
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
