#pragma once

#include <vector>

#include "renderModule/BlockBlur.h"
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// What ssao.fs is given: SfeSsaoBlock.
#include "../../../bin/shaders/sfe_ssao_block.glsl"
	class SSAOPass : public RenderPass {
	public:
		struct Data {
			std::vector<Math::Vec3> mSsaoKernel;

			TextureHandle mNoiseTexture;
			Held<FramebufferHandle> mSsaoFbo;
			Held<TextureHandle> mSsaoColorBuffer;
			Held<TextureHandle> mSsaoColorBufferBlur;
			Held<TextureHandle> mHistory[2]; // the occlusion gathered over the frames, this one's and the last's by turns

			Held<SamplerHandle> sampler;

			int mKernelSize = 16;
			float mRadius = 0.5f;
			float mBias = 0.7f;
			int samples = 16;
			float intencity = 1.5f;
			float scale = 0.5f;
			float sample_rad = 1.2f;
			float max_distance = 0.01f;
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
			uint32_t mainParamsBufferId = UINT32_MAX;
			Render::TextureHandle position;
			Render::TextureHandle normal;
			Render::TextureHandle material;
			Render::BufferHandle camera;
		};
		PerFrame<Slot> mSlots;

		bool ssaoDebugWindow = false;
		Data mData{};

		Held<PipelineHandle> mainPipeline;

		Held<RenderPassHandle> main;

		Held<Render::DescriptorSetLayoutHandle> mainTexSetLayout;
		// The AO's 4x4 pattern averaged back together (block_blur.cs).
		BlockBlur mBlur;
		std::vector<Held<ShaderModuleHandle>> mShaders;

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
