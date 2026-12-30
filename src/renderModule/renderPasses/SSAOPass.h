#pragma once

#include <vector>

#include "renderModule/BlockBlur.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What ssao.cs is given: SfeSsaoBlock.
#include "../../../bin/shaders/sfe_ssao_block.glsl"
	// The ambient occlusion of what the scene's depth holds: searched for (ssao.cs), gathered over the frames
	// (ssao_history.cs) and blurred (BlockBlur). Dispatches alone, so it may work beside the drawing (PassEntry::beside).
	class SSAOPass : public RenderPass {
	public:
		struct Data {
			Held<TextureHandle> mSsaoColorBuffer;
			Held<TextureHandle> mSsaoColorBufferBlur;
			Held<TextureHandle> mHistory[2]; // the occlusion gathered over the frames, this one's and the last's by turns

			Held<SamplerHandle> sampler;
		};

		void init(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;
	private:

		SfeSsaoBlock params{};
		// One set per frame slot: the G-buffer it samples alternates with the slot, and writing a set the previous
		// frame still binds costs a copy of it. Each keeps what it was last written with.
		struct Slot {
			Held<Render::DescriptorSetHandle> mainSet;
			Render::TextureHandle out;
			uint32_t mainParamsBufferId = UINT32_MAX;
			Render::TextureHandle position;
			Render::TextureHandle material;
			Render::BufferHandle camera;
		};
		PerFrame<Slot> mSlots;

		Data mData{};

		Held<ShaderModuleHandle> mMainShader;
		Held<PipelineHandle> mainPipeline;
		Held<Render::DescriptorSetLayoutHandle> mainTexSetLayout;
		// The AO's 4x4 pattern averaged back together (block_blur.cs).
		BlockBlur mBlur;

		// The frames gathered before the blur (ssao_history.cs): this frame's occlusion and the last history in, the new
		// history out.
		struct Gather {
			Held<Render::DescriptorSetHandle> set;
			Render::TextureHandle source, depth, velocity, out;
			Render::BufferHandle camera;
		};
		PerFrame<Gather> mGather[2]; // by which history is written
		Held<Render::DescriptorSetLayoutHandle> mGatherLayout;
		Held<ShaderModuleHandle> mGatherShader;
		Held<PipelineHandle> mGatherPipeline;
		int mTurn = 0;
		int mGatheredAt = -1; // the frame (RenderData::taaFrame) the last history is of; -1 none

		// The AO's size, and the frame's pixels each way a texel of it stands for (sfeHalfSizePixels).
		int mSsaoW = 0;
		int mSsaoH = 0;
		int mSsaoPixels = 2;
	};
}
