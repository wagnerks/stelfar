#pragma once

#include <array>
#include <vector>

#include "renderModule/Held.h"
#include "renderModule/renderPasses/FinalDepthTargets.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The atmosphere behind everything, for a scene with a SkyComponent: drawn on the far plane after lighting, so
	// only the pixels no surface covered take it. Its clouds first, marched through their layer (sfe_clouds.glsl) into
	// a target of their own a few times smaller than the picture (Params "Clouds" / "scale down"), the sky reading them
	// from there (sky_clouds.fs, atmosphere.fs): the reads close enough together along a ray for a cloud's edge to come
	// out smooth cost too much for every pixel of the picture. One texel of each two by two of it marched a frame, in
	// turn, by the two by two's four pixels together, and the other three carried over from the frame before as the
	// camera turned; those with nothing to carry over filled from the marched ones round them (sky_clouds_fill.fs).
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

		// The clouds' targets, this frame's and last frame's in turn (mNow the one last filled), the one they are drawn
		// into before the fill, how many times smaller than the picture they were made and their size, even each way; and
		// what draws and fills them.
		Held<RenderPassHandle> mCloudPass;
		Held<PipelineHandle> mCloudPipeline;
		Held<PipelineHandle> mFillPipeline;
		Held<DescriptorSetLayoutHandle> mCloudLayout;
		std::vector<Held<DescriptorSetHandle>> mCloudSets; // one per frame slot
		std::vector<Held<DescriptorSetHandle>> mFillSets; // one per frame slot
		std::array<Held<TextureHandle>, 2> mClouds;
		std::array<Held<FramebufferHandle>, 2> mCloudFbos;
		Held<TextureHandle> mDrawn;
		Held<FramebufferHandle> mDrawnFbo;
		int mCloudsDivisor = 0;
		uint32_t mCloudsWidth = 0;
		uint32_t mCloudsHeight = 0;
		// Which target was drawn last, the frames counted for whose texel is marched, whether the last one drawn holds
		// clouds to carry over, and the camera's turn (Atmosphere::SkyParams::invViewProj's inverse) and eye then.
		uint32_t mNow = 0;
		uint32_t mFrame = 0;
		bool mCarried = false;
		Math::Mat4 mTurnBefore;
		Math::Vec3 mEyeBefore;
		Held<SamplerHandle> mLinear;
		Held<SamplerHandle> mNearest;
	};
}
