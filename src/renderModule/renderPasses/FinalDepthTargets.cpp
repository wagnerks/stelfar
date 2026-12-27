#include "FinalDepthTargets.h"

#include "core/Engine.h"
#include "renderModule/GBuffer.h"
#include "renderModule/RenderResources.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render::RenderPasses {
	FramebufferHandle FinalDepthTargets::get(const SystemsModule::RenderData& renderData, const RenderPassHandle renderPass) {
		const auto color = renderData.frame.texture(FrameId::Final);
		const auto depth = renderData.frame.texture(FrameId::GBufferDepth);
		if (!color || !depth || !renderData.resources) {
			return {};
		}
		return renderData.resources->framebuffer(color, depth, renderPass);
	}

	RenderPassHandle createFinalDepthRenderPass(const bool stencil) {
		RenderPassDesc desc;
		desc.colorAttachmentCount = 1;
		desc.colorAttachments[0].loadOp = AttachmentLoadOp::Load;
		desc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
		desc.colorAttachments[0].format = TextureFormat::RGBA16F;
		desc.hasDepthStencil = true;
		desc.depthAttachment.loadOp = AttachmentLoadOp::Load;
		desc.depthAttachment.storeOp = AttachmentStoreOp::Store;
		desc.depthAttachment.format = kGBufferDepthFormat;
		desc.depthAttachment.clipZeroToOne = true;
		desc.depthAttachment.hasStencil = stencil;
		return Engine::instance()->rhi()->createRenderPass(desc);
	}

	// Set 0 in sfe_transmission.glsl. Binding 7 is the mesh material table.
	namespace {
		constexpr uint32_t kColour = 6;
		constexpr uint32_t kDepth = 12;
	}

	void TransparentLayer::init(SystemsModule::RenderData& data, const AddressMode edge, const bool stencil) {
		SamplerDesc sampler;
		sampler.addressU = sampler.addressV = edge;
		mLinear = own(Engine::instance()->rhi()->createSampler(sampler));
		mPass = own(createFinalDepthRenderPass(stencil));
		resize(data);
	}

	void TransparentLayer::resize(SystemsModule::RenderData& data) {
		mResources = data.resources;
		// Made again at the new size by the next layer drawn.
		mCopy.reset();
	}

	const ScreenTarget& TransparentLayer::copy() {
		return mCopy.use([this] { return screenTarget(*mResources, kSceneCopy, {}); });
	}

	void TransparentLayer::layout(DescriptorSetLayoutDesc& desc) {
		for (const auto binding : { kColour, kDepth }) {
			desc.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
		}
	}

	bool TransparentLayer::prepare(const SystemsModule::RenderData& data) {
		mSource = data.frame.framebuffer(FrameId::Final);
		mDestination = mTargets.get(data, mPass);
		mDepth = data.frame.texture(FrameId::SceneDepth);
		mNearest = data.frame.sampler(FrameId::SceneDepth);
		return mSource && mDestination && mDepth && mNearest && mResources && mLinear.get();
	}

	WriteDescriptor TransparentLayer::colour(const DescriptorSetHandle set) {
		return { .set = set, .binding = kColour, .images{ { copy().texture, mLinear } } };
	}

	WriteDescriptor TransparentLayer::depth(const DescriptorSetHandle set) const {
		return { .set = set, .binding = kDepth, .images{ { mDepth, mNearest } } };
	}

	void TransparentLayer::begin(const CommandListHandle cmd) {
		auto* rhi = Engine::instance()->rhi();
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		RenderPassBeginInfo begin;
		begin.framebuffer = mDestination;
		begin.renderPass = mPass;
		begin.width = screen.renderW;
		begin.height = screen.renderH;
		rhi->cmdBlit(cmd, mSource, copy().framebuffer, BlitMask::Color, BlitFilter::Nearest);
		rhi->cmdBeginRenderPass(cmd, begin);
	}
}
