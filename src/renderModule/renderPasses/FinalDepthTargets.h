#pragma once

#include "renderModule/Held.h"

namespace SFE::SystemsModule {
	struct RenderData;
}

namespace SFE::Render::RenderPasses {
	// Framebuffers over the lit image with the scene's depth, for a pass that draws into the picture after lighting
	// and tests against what is already there. Both textures alternate between frames, so there is one framebuffer per
	// pair they come in (and render pass), kept by the frame's Render::Resources and let go of, all of them at once,
	// whenever the frame's targets change (a new size, a pass made or let go): none outlives a target it is over, drawn
	// with again or not.
	class FinalDepthTargets {
	public:
		// Empty until the frame has both.
		FramebufferHandle get(const SystemsModule::RenderData& renderData, RenderPassHandle renderPass);
	};

	// Loads and keeps an RGBA16F colour and a kGBufferDepthFormat depth, the attachments FinalDepthTargets holds. With the
	// `stencil` its pipelines may test and mark the depth's stencil: what the passes before left in it is undefined.
	RenderPassHandle createFinalDepthRenderPass(bool stencil = false);

	// A layer of refractive surfaces. Colour includes all earlier layers. Depth is the immutable
	// SceneDepthPass snapshot, so that writing the nearest face cannot feed back into the shader.
	class TransparentLayer {
	public:
		void init(SystemsModule::RenderData& data, AddressMode edge = AddressMode::ClampToEdge, bool stencil = false);
		void resize(SystemsModule::RenderData& data);
		static void layout(DescriptorSetLayoutDesc& desc);
		RenderPassHandle pass() const { return mPass; }
		bool prepare(const SystemsModule::RenderData& data);
		WriteDescriptor colour(DescriptorSetHandle set) const;
		WriteDescriptor depth(DescriptorSetHandle set) const;
		void begin(CommandListHandle cmd) const;

	private:
		FinalDepthTargets mTargets;
		Held<RenderPassHandle> mPass;
		Held<SamplerHandle> mLinear;
		Held<TextureHandle> mCopy;
		Held<FramebufferHandle> mCopyFbo;
		FramebufferHandle mSource, mDestination;
		TextureHandle mDepth;
		SamplerHandle mNearest;
	};
}
