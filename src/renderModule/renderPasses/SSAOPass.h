#pragma once

#include <vector>

#include "renderModule/BlockBlur.h"
#include "renderModule/Held.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	class SSAOPass : public RenderPass {
	public:
		struct Data {
			std::vector<Math::Vec3> mSsaoKernel;

			TextureHandle mNoiseTexture;
			Held<FramebufferHandle> mSsaoFbo;
			Held<TextureHandle> mSsaoColorBuffer;
			Held<TextureHandle> mSsaoColorBufferBlur;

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
		// ssao.fs's: the power, foliage's floor, the radius and the thickness from GraphicsSettings each frame.
		struct SSAOParams
		{
			float intensity = 1.5f;
			float foliageFloor = 0.85f;
			float radius = 1.5f;
			float thickness = 0.5f;
			// TAA jitter phase. Rotates the sample disc per frame so the static screen-space
			// pattern averages out in the TAA resolve instead of standing still as ribbing.
			float frameIndex = 0.f;
		};

		SSAOParams params;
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
		std::vector<Slot> mSlots;

		bool ssaoDebugWindow = false;
		Data mData{};

		Held<PipelineHandle> mainPipeline;

		Held<RenderPassHandle> main;

		Held<Render::DescriptorSetLayoutHandle> mainTexSetLayout;
		// The AO's 4x4 pattern averaged back together (block_blur.cs).
		BlockBlur mBlur;
		std::vector<Held<ShaderModuleHandle>> mShaders;

		// The AO's size, and the frame's pixels each way a texel of it stands for (sfeHalfSizePixels).
		int mSsaoW = 0;
		int mSsaoH = 0;
		int mSsaoPixels = 2;
	};
}
