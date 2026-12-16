#include "SkyCoverRaysPass.h"

#include <algorithm>
#include <cstddef>

#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/LodRule.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "renderModule/renderPasses/SkyCoverPass.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
	// What its passes over the map are pushed: SfeSkyCoverMap.
#include "../../../bin/shaders/sfe_sky_cover_push.glsl"
}
using SFE::Render::SfeSkyCoverMap;

void SkyCoverRaysPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	// Every texel written, so nothing to clear; an integer target is never blended.
	RenderPassDesc passDesc;
	passDesc.colorAttachmentCount = 1;
	passDesc.colorAttachments[0].loadOp = AttachmentLoadOp::DontCare;
	passDesc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	passDesc.colorAttachments[0].format = TextureFormat::RGBA32UI;
	mPass = own(rhi->createRenderPass(passDesc));

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	nearest.addressU = AddressMode::ClampToEdge;
	nearest.addressV = AddressMode::ClampToEdge;
	mNearest = own(rhi->createSampler(nearest));

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSlots.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& slot : mSlots) {
		slot.set = own(rhi->allocateDescriptorSet(mLayout));
	}

	GraphicsPipelineDesc desc;
	desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
	desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
	desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
	desc.topology = PrimitiveTopology::Triangles;
	desc.cullMode = CullMode::None;
	desc.depthStencilState.depthTest = false;
	desc.depthStencilState.depthWrite = false;
	desc.renderPass = mPass;
	desc.descriptorSetLayouts = { mLayout };
	desc.pushConstantSize = sizeof(SfeSkyCoverMap);
	desc.pushConstantStages = ShaderStage::Fragment;
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/deferred_shading.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_cover_rays.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(desc));

	// The own walk: -1 where nothing is walked; the depth cleared to the farthest, the marked pixels put nearest.
	RenderPassDesc ownDesc;
	ownDesc.colorAttachmentCount = 1;
	ownDesc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	ownDesc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	ownDesc.colorAttachments[0].clearColor = { -1.f, -1.f, -1.f, -1.f };
	ownDesc.colorAttachments[0].format = TextureFormat::R16F;
	ownDesc.hasDepthStencil = true;
	ownDesc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
	ownDesc.depthAttachment.storeOp = AttachmentStoreOp::DontCare;
	ownDesc.depthAttachment.clearDepth = 1.f;
	ownDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
	mOwnPass = own(rhi->createRenderPass(ownDesc));
	desc.renderPass = mOwnPass;
	// Marks by its depth whatever the depth holds, then walks only where it marked: tested before the shader, the full
	// screen's quad passes there alone, as near as the mark or nearer whichever way the backend's depth runs.
	desc.depthStencilState.depthTest = true;
	desc.depthStencilState.depthWrite = true;
	desc.depthStencilState.depthCompareOp = CompareOp::Always;
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_cover_mark.fs"));
	mMark = own(rhi->createGraphicsPipeline(desc));
	desc.depthStencilState.depthWrite = false;
	desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_cover_walk.fs"));
	mWalk = own(rhi->createGraphicsPipeline(desc));

	resize(renderDataHandle);
}

void SkyCoverRaysPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	// A texel for every second pixel each way up to 2160 lines, every fourth from there (sfeHalfSizePixels): as many rays
	// as a screen 1080 lines high walks. Let go of first, as the divisor it was asked over may have changed with the size.
	mFbo.reset();
	mRays.reset();
	screenTarget(*renderDataHandle.resources, name() + ".rays", mRays, mFbo, mPass, TextureFormat::RGBA32UI,
		static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH))));
	const auto w = static_cast<uint32_t>((std::max)(1, screen.renderW));
	const auto h = static_cast<uint32_t>((std::max)(1, screen.renderH));
	mOwnFbo = {};
	TextureDesc ownDesc;
	ownDesc.width = w;
	ownDesc.height = h;
	ownDesc.format = TextureFormat::R16F;
	ownDesc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
	ownDesc.debugName = "Sky rays own";
	mOwn = own(rhi->createTexture(ownDesc));
	TextureDesc depthDesc;
	depthDesc.width = w;
	depthDesc.height = h;
	depthDesc.format = TextureFormat::DEPTH_COMPONENT32;
	depthDesc.usage = TextureUsage::DepthStencilAttachment;
	depthDesc.debugName = "Sky rays own depth";
	mOwnDepth = own(rhi->createTexture(depthDesc));
	FramebufferDesc fb;
	fb.width = w;
	fb.height = h;
	fb.renderPass = mOwnPass;
	fb.colorAttachments = { { mOwn.get() } };
	FramebufferAttachmentDesc depthAttachment;
	depthAttachment.texture = mOwnDepth;
	fb.depthStencilAttachment = depthAttachment;
	mOwnFbo = own(rhi->createFramebuffer(fb));
}

void SkyCoverRaysPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto* rhi = Engine::instance()->rhi();
	auto& frame = renderDataHandle.frame;
	const SkyCoverPass* cover = nullptr;
	for (const auto& pass : ECSHandler::getSystem<SystemsModule::RenderSystem>()->renderPasses()) {
		if (const auto* found = dynamic_cast<const SkyCoverPass*>(pass.get()); found && found->drawn()) {
			cover = found;
		}
	}
	const auto depth = frame.texture(FrameId::SceneDepth);
	const auto normal = frame.texture(FrameId::GBufferNormal);
	const auto map = frame.texture(SkyCoverPass::kMap);
	if (!cover || !depth || !normal || !map || !renderDataHandle.cameraMatricesUBO) {
		return;
	}

	auto& slot = mSlots[rhi->frameInFlight() % mSlots.size()];
	if (slot.depth.id != depth.id || slot.normal.id != normal.id || slot.map.id != map.id
		|| slot.camera.id != renderDataHandle.cameraMatricesUBO.id) {
		slot.depth = depth;
		slot.normal = normal;
		slot.map = map;
		slot.camera = renderDataHandle.cameraMatricesUBO;
		rhi->updateDescriptorSets({
			{ .set = slot.set, .binding = 0, .images{ { depth, frame.sampler(FrameId::SceneDepth) } } },
			{ .set = slot.set, .binding = 1, .images{ { normal, frame.sampler(FrameId::GBufferNormal) } } },
			{ .set = slot.set, .binding = 2, .images{ { map, frame.sampler(SkyCoverPass::kMap) } } },
			{ .set = slot.set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		});
	}

	SfeSkyCoverMap push{};
	push.matrix = cover->matrix();
	push.cover[0] = cover->lift();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = mPass;
	begin.framebuffer = mFbo;
	const int stride = static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH)));
	begin.width = (std::max)(1, screen.renderW / stride);
	begin.height = (std::max)(1, screen.renderH / stride);
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	const DescriptorSetHandle set = slot.set;
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1);
	rhi->cmdPushConstants(cmd, mPipeline, ShaderStage::Fragment, &push, sizeof(push));
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	begin.renderPass = mOwnPass;
	begin.framebuffer = mOwnFbo;
	begin.width = (std::max)(1, screen.renderW);
	begin.height = (std::max)(1, screen.renderH);
	rhi->cmdBeginRenderPass(cmd, begin);
	for (const PipelineHandle pipeline : { mMark.get(), mWalk.get() }) {
		rhi->cmdBindPipeline(cmd, pipeline);
		rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1);
		rhi->cmdPushConstants(cmd, pipeline, ShaderStage::Fragment, &push, sizeof(push));
		Utils::renderQuad(cmd);
	}
	rhi->cmdEndRenderPass(cmd);
	frame.set(kRays, { .texture = mRays, .sampler = mNearest });
	frame.set(kOwn, { .texture = mOwn, .sampler = mNearest });
}
