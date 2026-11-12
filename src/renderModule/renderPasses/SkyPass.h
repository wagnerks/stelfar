#pragma once

#include <vector>

#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The atmosphere behind everything, for a scene with a SkyComponent: drawn on the far plane after lighting, so
	// only the pixels no surface covered take it. Its clouds first, marched through their layer (sfe_clouds.glsl) into
	// a target of their own: a quarter of the sky's pixels a frame, in turn, the rest carried over from the frames
	// before, turned with the camera (clouds.fs).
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

		// The clouds: written into one target while the other, last frame's, is read, in turn.
		Held<RenderPassHandle> mCloudPass;
		Held<PipelineHandle> mCloudPipeline;
		Held<DescriptorSetLayoutHandle> mCloudLayout;
		std::vector<Held<DescriptorSetHandle>> mCloudSets; // one per frame slot
		Held<TextureHandle> mClouds[2];
		Held<FramebufferHandle> mCloudFbos[2];
		Held<SamplerHandle> mNearest;
		uint32_t mFrame = 0;
		// Where the eye was last frame: one gone further than the clouds could follow starts them over.
		float mEyeBefore[3]{};
	};
}
