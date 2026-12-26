#pragma once
#include <vector>
#include "renderModule/GpuShared.h"
#include "renderModule/Held.h"
#include "renderModule/PerFrame.h"
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render {
	struct Font;
}

namespace SFE::Render::RenderPasses {
	// The block the post shaders share: SfePostBlock.
#include "../../../bin/shaders/sfe_post.glsl"
	class FinalPass : public RenderPass {
	public:
		// The eye as adapted (luminance_adapt.fs, one texel: sfeEyeExposure), for others to know how the picture is exposed: this
		// frame's from here on, the last one's to what is drawn before.
		static constexpr const char* kEye = "final.eye";
		// The picture the exposure is worked out by, where it is not the one drawn: told, for each frame it is so and empty else,
		// by a pass that lays something on the eye itself (a haze, a dirty visor), before it does -- the eye stays used to the
		// scene behind it. Of any size.
		static constexpr const char* kMetered = "final.metered";
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// How much of the sky's light reaches the eye under the scene's shelters; where the camera is and which way it
		// looks, for the debug overlay.
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
		void resize(SystemsModule::RenderData& renderDataHandle) override;

	private:
		// The shader modules its pipelines are made of, let go of with it.
		std::vector<Held<ShaderModuleHandle>> mShaders;
		Math::Vec3 mCameraPos{};
		Math::Vec3 mCameraRot{};
		Held<PipelineHandle> makeFullscreen(RenderHardwareInterface* rhi, RenderPassHandle renderPass, const char* vsPath, const char* fsPath);

		// The debug overlay: the text, and behind it a graph of the last few seconds of frame and GPU times.
		// Pixels, with the origin at the top left of the render target.
		struct Rect {
			float x = 0.f;
			float y = 0.f;
			float width = 0.f;
			float height = 0.f;
		};
		void drawOverlay(Render::CommandListHandle cmd, int screenWidth, int screenHeight);
		void addRect(const Rect& rect, std::vector<Math::Vec2>& out) const;
		// `samples` is a ring starting at `cursor`, drawn left to right.
		void addGraph(const Rect& rect, const float* samples, int count, int cursor, float scale, std::vector<Math::Vec2>& out) const;
		void drawShapes(Render::CommandListHandle cmd, PipelineHandle pipeline, const std::vector<Math::Vec2>& vertices, const Math::Vec4& color);

		Held<PipelineHandle> mOverlayFillPipeline; // triangles: the panel behind the graphs
		Held<PipelineHandle> mOverlayLinePipeline; // line segments: the graphs themselves
		std::vector<Math::Vec2> mOverlayVertices; // kept between frames so building the graph does not allocate
		float mScreenWidth = 0.f;
		float mScreenHeight = 0.f;

		// What glows, a quarter of the picture's size each way: a compute pipeline (bloom_extract.cs) of its own layout.
		Held<PipelineHandle> mBloomPipeline;
		Held<DescriptorSetLayoutHandle> mBloomLayout;
		Held<PipelineHandle> mPostPipeline;
		// The frame through the tonemap alone, for the sharpening to read its neighbours from.
		Held<PipelineHandle> mTonePipeline;
		FrameSets mToneSets;
		Held<TextureHandle> mToneTex;
		Held<FramebufferHandle> mToneFbo;
		Held<RenderPassHandle> mBloomPass;
		Held<RenderPassHandle> mDisplayPass;
		Held<DescriptorSetLayoutHandle> mLayout;
		FrameSets mBloomSets;
		FrameSets mPostSets;
		Held<SamplerHandle> mSampler;

		// The post shaders' block (sfe_post.glsl).
		SfePostBlock mPostParams{};

		// Auto exposure and the sun's visibility for the flare: the frame's log luminance from 64x64 down to 1x1, and
		// what the eye has adapted to, carried from frame to frame in two 1x1 targets that take turns.
		struct Target {
			Held<TextureHandle> texture;
			Held<FramebufferHandle> fbo;
			uint32_t width = 0;
			uint32_t height = 0;
		};
		Target makeTarget(const char* name, uint32_t width, uint32_t height);
		// `pipeline` over the whole of `target`, reading what `writes` puts in `set` and the post block.
		void fill(Render::CommandListHandle cmd, PipelineHandle pipeline, DescriptorSetHandle set, const Target& target,
			std::vector<WriteDescriptor> writes, const TransientAllocation& post);
		void adapt(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd, TextureHandle src, const TransientAllocation& post);
		std::vector<Target> mLuminance;
		Target mAdapted[2];
		uint32_t mAdaptedCurrent = 0;
		bool mAdaptedValid = false;
		Held<PipelineHandle> mLuminanceLogPipeline;
		Held<PipelineHandle> mLuminanceDownPipeline;
		Held<PipelineHandle> mAdaptPipeline;
		PerFrame<std::vector<Held<DescriptorSetHandle>>> mAdaptSets; // per frame slot, one per step

		// The wide glow ("Graphics/glow"), drawn only while it is on: what is brighter than white, halved level by level, then
		// gathered back up from the coarsest into mGlowUp[0].
		void glow(Render::CommandListHandle cmd, TextureHandle src, const TransientAllocation& post);
		std::vector<Target> mGlowDown;
		std::vector<Target> mGlowUp;
		Held<PipelineHandle> mGlowExtractPipeline;
		Held<PipelineHandle> mGlowDownPipeline;
		Held<PipelineHandle> mGlowUpPipeline;
		PerFrame<std::vector<Held<DescriptorSetHandle>>> mGlowSets; // per frame slot, one per step

		Held<TextureHandle> mBloomTex; // written by bloom_extract.cs
		// The frames a glare source was last seen in (bloom_extract.cs).
		Held<BufferHandle> mGlareSeen;
		Held<TextureHandle> mDisplayTex;
		Held<FramebufferHandle> mDisplayFbo;
		Font* mOverlayFont = nullptr;
	};
}
