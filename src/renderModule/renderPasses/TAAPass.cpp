#include "TAAPass.h"

#include "mathModule/MatrixOperations.h"

#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Clocks.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "rhi/Upscale.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// What resolves the frames into the picture: this pass's own resolve, or the device's own upscaler where it has one
	// (RenderHardwareInterface::upscaler, DLSS on an NVIDIA card) -- only drawing up, or always (at the render's own size too).
	int& kUpscaler = SFE::Params::value("Graphics", "upscaler", 1, { .help = "What resolves the frames into the picture: 0 the "
		"engine's own temporal resolve (TAAPass), 1 the device's own upscaler (DLSS) where it has one when the render is drawn "
		"up, 2 the device's always, at the render's own size too (DLAA).", .min = 0.f, .max = 2.f });
	int& kUpscalerModel = SFE::Params::value("Graphics", "upscaler model", 0, { .help = "Which of the device's own upscaler's "
		"models draws up (DLSS: its preset, 11 for K, 13 for M); 0 the one it picks for the way it draws up.", .min = 0.f,
		.max = 15.f });
}

bool TAAPass::drawsUp() {
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	return screen.postW != screen.renderW || screen.postH != screen.renderH;
}

bool TAAPass::byDriver() const {
	if (kUpscaler <= 0 || mDriverRefused || (kUpscaler < 2 && !drawsUp())) {
		return false;
	}
	// Last: a device's upscaler still starting is waited for.
	return Engine::instance()->rhi()->upscaler() != nullptr;
}

SFE::Render::GraphicsPipelineDesc TAAPass::fullscreenPipeline() {
	SFE::Render::GraphicsPipelineDesc desc;
	desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(SFE::Vertex2D)), SFE::Render::VertexInputRate::PerVertex);
	desc.layout.attributes.emplace_back(0, 0, SFE::Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex2D, position)), false);
	desc.layout.attributes.emplace_back(1, 0, SFE::Render::VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(SFE::Vertex2D, texCoords)), false);
	desc.topology = SFE::Render::PrimitiveTopology::Triangles;
	desc.cullMode = SFE::Render::CullMode::None;
	desc.depthStencilState.depthTest = false;
	desc.depthStencilState.depthWrite = false;
	desc.descriptorSetLayouts = { mLayout };
	desc.shaders.vertex = keep(mShaders, Engine::instance()->rhi()->loadShader(SFE::Render::ShaderStage::Vertex, "shaders/fullscreen.vs"));
	return desc;
}

void TAAPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SFE::Render::SamplerDesc lin;
	lin.minFilter = SFE::Render::FilterMode::Linear;
	lin.magFilter = SFE::Render::FilterMode::Linear;
	mLinear = own(rhi->createSampler(lin));
	SFE::Render::SamplerDesc nearS;
	nearS.minFilter = SFE::Render::FilterMode::Nearest;
	nearS.magFilter = SFE::Render::FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearS));

	SFE::Render::RenderPassDesc rpDesc;
	rpDesc.colorAttachmentCount = 1;
	rpDesc.colorAttachments[0].loadOp = SFE::Render::AttachmentLoadOp::Clear;
	rpDesc.colorAttachments[0].storeOp = SFE::Render::AttachmentStoreOp::Store;
	rpDesc.colorAttachments[0].format = SFE::Render::TextureFormat::RGBA16F;
	mRenderPass = own(rhi->createRenderPass(rpDesc));
	// Drawing up, the depth at the picture's size beside it.
	rpDesc.hasDepthStencil = true;
	rpDesc.depthAttachment.loadOp = SFE::Render::AttachmentLoadOp::DontCare;
	rpDesc.depthAttachment.storeOp = SFE::Render::AttachmentStoreOp::Store;
	rpDesc.depthAttachment.format = SFE::Render::TextureFormat::DEPTH_COMPONENT32;
	mUpRenderPass = own(rhi->createRenderPass(rpDesc));

	SFE::Render::DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(3, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(4, SFE::Render::DescriptorType::CombinedImageSampler, SFE::Render::ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, SFE::Render::DescriptorType::UniformBufferDynamic, SFE::Render::ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	// One set per frame slot: what it binds alternates with the slot, and writing a set the previous
	// frame still binds costs a copy of it.
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mSets.push_back(own(rhi->allocateDescriptorSet(mLayout)));
	}

	auto pipelineDesc = fullscreenPipeline();
	pipelineDesc.renderPass = mRenderPass;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment, "shaders/taa.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
	// Drawing up: every pixel of the picture gets the depth of the render's pixel it is drawn from.
	pipelineDesc.renderPass = mUpRenderPass;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = SFE::Render::CompareOp::Always;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment, "shaders/taa.fs?SFE_TAA_UP"));
	mUpPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));

	// Without asking the device for its upscaler, which may still be starting (RenderHardwareInterface::upscaler): the first
	// frame drawn makes what it takes (makeTargets).
	mMotionPipeline.reset();
	mDepthPipeline.reset();
	mMotionPass.reset();
	mDepthPass.reset();
	makeTargets(renderDataHandle, false);
}

void TAAPass::makeDriverPasses() {
	auto* rhi = Engine::instance()->rhi();
	// The motion it takes at the render's size, and the depth at the picture's drawn alone (upscale_inputs.fs).
	SFE::Render::RenderPassDesc motionDesc;
	motionDesc.colorAttachmentCount = 1;
	motionDesc.colorAttachments[0].loadOp = SFE::Render::AttachmentLoadOp::DontCare;
	motionDesc.colorAttachments[0].storeOp = SFE::Render::AttachmentStoreOp::Store;
	motionDesc.colorAttachments[0].format = SFE::Render::TextureFormat::RG16F;
	mMotionPass = own(rhi->createRenderPass(motionDesc));
	SFE::Render::RenderPassDesc depthDesc;
	depthDesc.hasDepthStencil = true;
	depthDesc.depthAttachment.loadOp = SFE::Render::AttachmentLoadOp::DontCare;
	depthDesc.depthAttachment.storeOp = SFE::Render::AttachmentStoreOp::Store;
	depthDesc.depthAttachment.format = SFE::Render::TextureFormat::DEPTH_COMPONENT32;
	mDepthPass = own(rhi->createRenderPass(depthDesc));

	auto pipelineDesc = fullscreenPipeline();
	pipelineDesc.renderPass = mMotionPass;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment,
		"shaders/upscale_inputs.fs?SFE_UPSCALE_MOTION"));
	mMotionPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
	pipelineDesc.renderPass = mDepthPass;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = SFE::Render::CompareOp::Always;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(SFE::Render::ShaderStage::Fragment,
		"shaders/upscale_inputs.fs?SFE_UPSCALE_DEPTH"));
	mDepthPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
}

void TAAPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// Another size: the device's upscaler may take it.
	mDriverRefused = false;
	// For whichever resolved last: the next frame drawn asks again (render).
	makeTargets(renderDataHandle, mForDriver);
}

void TAAPass::makeTargets(SystemsModule::RenderData& renderDataHandle, const bool forDriver) {
	mForDriver = forDriver;
	if (forDriver && !mMotionPass) {
		makeDriverPasses();
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	auto* rhi = Engine::instance()->rhi();
	// At the resolved picture's size: the render's, or the window's where the resolve draws it up. Written by compute
	// shaders too where the device's upscaler draws into them; let go of first, so they are made again as asked.
	for (int i = 0; i < 2; ++i) {
		mFbo[i].reset();
		mHistory[i].reset();
	}
	for (int i = 0; i < 2; ++i) {
		SFE::Render::TargetDesc historyDesc;
		historyDesc.format = SFE::Render::TextureFormat::RGBA16F;
		historyDesc.post = true;
		if (forDriver) {
			historyDesc.usage = historyDesc.usage | SFE::Render::TextureUsage::Storage;
		}
		mHistory[i] = renderDataHandle.resources->target(name() + (i == 0 ? ".history0" : ".history1"), historyDesc);
		if (!mHistory[i]) {
			continue;
		}
		SFE::Render::FramebufferDesc fb;
		fb.width = static_cast<uint32_t>((std::max)(1, screen.postW));
		fb.height = static_cast<uint32_t>((std::max)(1, screen.postH));
		fb.renderPass = mRenderPass;
		fb.colorAttachments = { { mHistory[i].get() } };
		mFbo[i] = own(rhi->createFramebuffer(fb));
	}
	for (auto& fbo : mUpFbo) {
		fbo.reset();
	}
	mDepthFbo.reset();
	mMotionFbo.reset();
	mMotion.reset();
	mDepth.reset();
	if (drawsUp() && mUpRenderPass) {
		SFE::Render::TargetDesc depthDesc;
		depthDesc.format = SFE::Render::TextureFormat::DEPTH_COMPONENT32;
		depthDesc.usage = SFE::Render::TextureUsage::DepthStencilAttachment | SFE::Render::TextureUsage::Sampled;
		depthDesc.post = true;
		mDepth = renderDataHandle.resources->target(name() + ".depth", depthDesc);
		for (int i = 0; i < 2; ++i) {
			if (!mDepth || !mHistory[i]) {
				break;
			}
			SFE::Render::FramebufferDesc fb;
			fb.width = static_cast<uint32_t>((std::max)(1, screen.postW));
			fb.height = static_cast<uint32_t>((std::max)(1, screen.postH));
			fb.renderPass = mUpRenderPass;
			fb.colorAttachments = { { mHistory[i].get() } };
			fb.depthStencilAttachment = { .texture = mDepth.get() };
			mUpFbo[i] = own(Engine::instance()->rhi()->createFramebuffer(fb));
		}
		if (forDriver && mDepth && mDepthPass) {
			SFE::Render::FramebufferDesc fb;
			fb.width = static_cast<uint32_t>((std::max)(1, screen.postW));
			fb.height = static_cast<uint32_t>((std::max)(1, screen.postH));
			fb.renderPass = mDepthPass;
			fb.depthStencilAttachment = { .texture = mDepth.get() };
			mDepthFbo = own(rhi->createFramebuffer(fb));
		}
	}
	if (forDriver && mMotionPass) {
		SFE::Render::screenTarget(*renderDataHandle.resources, name() + ".motion", mMotion, mMotionFbo, mMotionPass,
			SFE::Render::TextureFormat::RG16F);
	}
	// What it held was a picture of another size, or the other resolve's.
	mHasHistory = false;
}

bool TAAPass::resolveByDriver(SystemsModule::RenderData& renderDataHandle, SFE::Render::CommandListHandle cmd,
	const DescriptorSetHandle set, const SFE::Render::TransientAllocation& params, const bool up) {
	auto* rhi = Engine::instance()->rhi();
	auto& frame = renderDataHandle.frame;
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto color = frame.texture(SFE::Render::FrameId::Final);
	const auto gbufferDepth = frame.texture(SFE::Render::FrameId::GBufferDepth);
	if (!color || !gbufferDepth || !mMotion || !mMotionFbo || !mMotionPipeline || !mHistory[mWrite]
		|| (up && (!mDepthFbo || !mDepthPipeline))) {
		return false;
	}
	// The motion it takes: each surface's from the g-buffer, the sky's by the camera's turn, in render pixels.
	{
		SFE::Render::RenderPassBeginInfo beginInfo;
		beginInfo.renderPass = mMotionPass;
		beginInfo.framebuffer = mMotionFbo;
		beginInfo.width = screen.renderW;
		beginInfo.height = screen.renderH;
		rhi->cmdBeginRenderPass(cmd, beginInfo);
		rhi->cmdBindPipeline(cmd, mMotionPipeline);
		rhi->cmdBindDescriptorSets(cmd, mMotionPipeline, 0, &set, 1, &params.offset, 1);
		SFE::Render::Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
	}
	SFE::Render::UpscaleDesc desc;
	desc.color = color;
	desc.depth = gbufferDepth;
	desc.motion = mMotion;
	desc.output = mHistory[mWrite];
	desc.renderWidth = static_cast<uint32_t>(screen.renderW);
	desc.renderHeight = static_cast<uint32_t>(screen.renderH);
	desc.outputWidth = static_cast<uint32_t>(screen.postW);
	desc.outputHeight = static_cast<uint32_t>(screen.postH);
	// As the camera's, unturned: told so, a still picture stands stillest and comes out sharpest of the four ways of
	// turning it (by turns at 4K, 2026-12-02).
	desc.jitterX = renderDataHandle.taaJitterX;
	desc.jitterY = renderDataHandle.taaJitterY;
	desc.reset = !mHasHistory;
	desc.frameMs = Engine::instance()->getDeltaTime() * 1000.f;
	desc.model = static_cast<uint32_t>((std::max)(kUpscalerModel, 0));
	if (!rhi->cmdUpscale(cmd, desc)) {
		return false;
	}
	if (up) {
		// The depth at the picture's size, as the own resolve draws it up beside the picture (taa.fs, SFE_TAA_UP).
		SFE::Render::RenderPassBeginInfo beginInfo;
		beginInfo.renderPass = mDepthPass;
		beginInfo.framebuffer = mDepthFbo;
		beginInfo.width = screen.postW;
		beginInfo.height = screen.postH;
		rhi->cmdBeginRenderPass(cmd, beginInfo);
		rhi->cmdBindPipeline(cmd, mDepthPipeline);
		rhi->cmdBindDescriptorSets(cmd, mDepthPipeline, 0, &set, 1, &params.offset, 1);
		SFE::Render::Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
	}
	return true;
}

void TAAPass::render(SystemsModule::RenderData& renderDataHandle, SFE::Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;

	auto* rhi = Engine::instance()->rhi();
	// The resolver changed (the setting, or the device's upscaler refused these sizes): the targets made for the other.
	if (byDriver() != mForDriver) {
		makeTargets(renderDataHandle, byDriver());
	}
	const DescriptorSetHandle mSet = mSets[rhi->frameInFlight() % mSets.size()];
	auto& frame = renderDataHandle.frame;
	const auto src = frame.texture(SFE::Render::FrameId::Final);
	const auto pos = frame.texture(SFE::Render::FrameId::SceneDepth);
	const auto velocity = frame.texture(SFE::Render::FrameId::GBufferVelocity);
	// The pictures start again (a hold of the animation clock): nothing kept from before.
	if (SFE::Clocks::restarting()) {
		mHasHistory = false;
	}
	const bool up = drawsUp() && mUpPipeline && mDepth && mUpFbo[mWrite];
	const auto gbufferDepth = frame.texture(SFE::Render::FrameId::GBufferDepth);
	if (!src || !pos || !velocity || !mPipeline || (up && !gbufferDepth)) {
		return;
	}

	// Both unjittered. The shader needs the pair, not just the previous one: differencing them
	// gives a true motion vector, so a still camera samples the history at the pixel centre
	// instead of at this frame's jitter offset, which would feed the jitter back into it.
	mParams.prevPV = renderDataHandle.prevPV;
	mParams.curPV = renderDataHandle.current.PV;
	// The sky's: by the camera's turn alone, both frames' projections by their turns with no place in them. Inverted
	// with the eye's place in it, a thousand metres from the world's middle, the floats' rounding moved the sky's history
	// another way by up to half a pixel each frame the eye moved: the clouds trembled as one walked.
	{
		auto turned = renderDataHandle.current.view;
		turned[3][0] = turned[3][1] = turned[3][2] = 0.f;
		const Math::Mat4 turnNow = renderDataHandle.current.projection * turned;
		mParams.skyBefore = (mHasTurn ? mTurnBefore : turnNow) * Math::inverse(turnNow);
		mTurnBefore = turnNow;
		mHasTurn = true;
	}
	mParams.blend = renderDataHandle.graphics.taaBlend;
	mParams.reset = mHasHistory ? 0 : 1;
	mParams.jitter.x = renderDataHandle.taaJitterX;
	mParams.jitter.y = renderDataHandle.taaJitterY;
	{
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mParams.resolution.x = screen.renderW > 0 ? static_cast<float>(screen.renderW) : 1.f;
		mParams.resolution.y = screen.renderH > 0 ? static_cast<float>(screen.renderH) : 1.f;
	}
	const auto params = rhi->allocTransient(mParams);

	const int hist = 1 - mWrite;
	std::vector<SFE::Render::WriteDescriptor> writes;
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 0;
		w.images.push_back({ src, mLinear });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 1;
		w.images.push_back({ mHistory[hist], mLinear });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 2;
		// Always nearest: world position must never be filtered. Across a depth discontinuity a
		// linear tap blends foreground and background into a point that exists nowhere, which
		// reprojects far off and pins the current weight high on exactly the silhouette pixels
		// that need the history most.
		w.images.push_back({ pos, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 3;
		// Nearest for the same reason as the position: a filtered velocity across a silhouette points nowhere.
		w.images.push_back({ velocity, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 4;
		// The g-buffer's own depth, for the depth at the picture's size drawing up; bound all the same otherwise.
		w.images.push_back({ gbufferDepth ? gbufferDepth : pos, mNearest });
		writes.push_back(std::move(w));
	}
	{
		SFE::Render::WriteDescriptor w{};
		w.set = mSet;
		w.binding = 15;
		w.buffers.push_back({ params.buffer, 0, sizeof(SfeTaaBlock) });
		writes.push_back(std::move(w));
	}
	rhi->updateDescriptorSets(writes);

	if (mForDriver) {
		if (resolveByDriver(renderDataHandle, cmd, mSet, params, drawsUp())) {
			frame.set(SFE::Render::FrameId::Final, { .texture = mHistory[mWrite], .sampler = mLinear, .framebuffer = mFbo[mWrite] });
			if (drawsUp()) {
				frame.set(SFE::Render::FrameId::GBufferDepth, { .texture = mDepth, .sampler = mNearest });
				if (renderDataHandle.cameraMatricesPostUBO) {
					renderDataHandle.cameraMatricesUBO = renderDataHandle.cameraMatricesPostUBO;
				}
			}
			mWrite = hist;
			mHasHistory = true;
			return;
		}
		// It would not draw at these sizes: the own resolve until they change (its targets made again next frame).
		mDriverRefused = true;
	}

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	SFE::Render::RenderPassBeginInfo beginInfo;
	beginInfo.framebuffer = up ? mUpFbo[mWrite] : mFbo[mWrite];
	beginInfo.renderPass = up ? mUpRenderPass : mRenderPass;
	beginInfo.width = screen.postW;
	beginInfo.height = screen.postH;
	const auto pipeline = up ? mUpPipeline.get() : mPipeline.get();
	rhi->cmdBeginRenderPass(cmd, beginInfo);
	rhi->cmdBindPipeline(cmd, pipeline);
	rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &mSet, 1, &params.offset, 1);
	SFE::Render::Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	frame.set(SFE::Render::FrameId::Final, { .texture = mHistory[mWrite], .sampler = mLinear, .framebuffer = mFbo[mWrite] });
	if (up) {
		// From here on the picture is the larger one: what is drawn over it is tested against its depth, and placed by the
		// camera without the jitter (the resolve took it out), the screen lane its size.
		frame.set(SFE::Render::FrameId::GBufferDepth, { .texture = mDepth, .sampler = mNearest });
		if (renderDataHandle.cameraMatricesPostUBO) {
			renderDataHandle.cameraMatricesUBO = renderDataHandle.cameraMatricesPostUBO;
		}
	}
	mWrite = hist;
	mHasHistory = true;
}
