#pragma once
#include <memory>
#include <vector>
#include "mathModule/Forward.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "renderModule/WhileUsed.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What taa.fs and upscale_inputs.fs are given: SfeTaaBlock.
#include "../../../bin/shaders/sfe_taa_block.glsl"
	class TAAPass : public RenderPass {
	public:
		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		// Whether the resolve draws the render up to a larger picture now (ViewportData::postW, postH against renderW, renderH).
		static bool drawsUp();
		// Whether the device's own upscaler (RenderHardwareInterface::upscaler: DLSS) resolves in this pass's place now, by
		// Graphics/upscaler: 0 never, 1 drawing up, 2 always. Asked for so, it is started, and until it has this pass's own
		// resolve draws.
		bool byDriver();
		// The passes and pipelines the driver's upscaler is given its inputs by, at the first frame it resolves.
		void makeDriverPasses();
		// The history targets and what is built over them: storage too where the driver's upscaler writes them.
		void makeTargets(SystemsModule::RenderData& renderDataHandle, bool forDriver);
		// The driver's upscaler in the resolve's place: the motion it takes made, it drawn, and the depth at the picture's
		// size beside it drawing up. False, nothing drawn, where it would not.
		bool resolveByDriver(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd, DescriptorSetHandle set,
			const TransientAllocation& params, bool up);

		SfeTaaBlock mParams{};
		// Last frame's projection by the camera's turn alone, its place left out.
		Math::Mat4 mTurnBefore{ 1.f };
		bool mHasTurn = false;
		Held<TextureHandle> mHistory[2];
		Held<FramebufferHandle> mFbo[2];
		int mWrite = 0;
		// None in a TAA made again (its setting turned on): what it held before went with it.
		bool mHasHistory = false;
		Held<SamplerHandle> mLinear;
		Held<SamplerHandle> mNearest;
		Held<PipelineHandle> mPipeline;
		Held<RenderPassHandle> mRenderPass;
		// Drawing up: the picture and the depth at its size, the g-buffer's depth read where each of its pixels is drawn in
		// the render, so the passes after it test what they draw against the scene at the picture's size (FinalDepthTargets).
		Held<PipelineHandle> mUpPipeline;
		Held<RenderPassHandle> mUpRenderPass;
		Held<TextureHandle> mDepth;
		Held<FramebufferHandle> mUpFbo[2];
		// The driver's upscaler: its motion (every pixel's, the sky's by the camera's turn) at the render's size, and the depth
		// at the picture's size drawn alone. mForDriver: the targets made for it; mDriverRefused: it would not draw at these
		// sizes, the own resolve until they change.
		WhileUsed<std::shared_ptr<void>> mDriver{ "Device's upscaler" }; // it started (useUpscaler)
		bool mForDriver = false;
		bool mDriverRefused = false;
		Held<TextureHandle> mMotion;
		Held<FramebufferHandle> mMotionFbo;
		Held<RenderPassHandle> mMotionPass;
		Held<PipelineHandle> mMotionPipeline;
		Held<RenderPassHandle> mDepthPass;
		Held<PipelineHandle> mDepthPipeline;
		Held<FramebufferHandle> mDepthFbo;
		Held<DescriptorSetLayoutHandle> mLayout;
		FrameSets mSets;
		std::vector<Held<ShaderModuleHandle>> mShaders;
	};
}
