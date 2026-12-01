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
	// out smooth cost too much for every pixel of the picture. One texel of each block of it ("Clouds" / "march block"
	// texels each way) marched a frame, in turn, all of a frame's marches side by side in a target of their own, a two by
	// two's four pixels sharing each (sky_clouds_march.fs), and the other texels carried over from the frame before, from
	// where the clouds seen there were then as the camera turned and moved; those with nothing to carry over filled from
	// the marched ones round them (sky_clouds.fs).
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

		// The clouds' targets, this frame's and last frame's in turn (mNow the one last filled), the frame's marches (a two
		// by two a block), how many times smaller than the picture they were made, how many texels a block is each way,
		// their size, even each way; and what marches them and lays them out.
		Held<RenderPassHandle> mCloudPass;
		Held<PipelineHandle> mMarchPipeline;
		Held<PipelineHandle> mCloudPipeline;
		Held<DescriptorSetLayoutHandle> mMarchLayout;
		Held<DescriptorSetLayoutHandle> mCloudLayout;
		std::vector<Held<DescriptorSetHandle>> mMarchSets; // one per frame slot
		std::vector<Held<DescriptorSetHandle>> mCloudSets; // one per frame slot
		std::array<Held<TextureHandle>, 2> mClouds;
		std::array<Held<FramebufferHandle>, 2> mCloudFbos;
		Held<TextureHandle> mMarched;
		Held<FramebufferHandle> mMarchedFbo;
		int mCloudsDivisor = 0;
		int mMarchBlock = 0;
		uint32_t mCloudsWidth = 0;
		uint32_t mCloudsHeight = 0;
		uint32_t mMarchedWidth = 0;
		uint32_t mMarchedHeight = 0;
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
