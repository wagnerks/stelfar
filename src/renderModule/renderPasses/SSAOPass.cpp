#include "SSAOPass.h"

#include <algorithm>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "renderModule/LodRule.h"
#include "renderModule/PerFrame.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "debugModule/Benchmark.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

void SSAOPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	RenderPassDesc mainRPD;
	mainRPD.colorAttachmentCount = 1;
	mainRPD.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	mainRPD.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	mainRPD.colorAttachments[0].clearColor = {1.f, 1.f, 1.f, 1.f};
	mainRPD.colorAttachments[0].format = TextureFormat::R8;
	main = own(rhi->createRenderPass(mainRPD));

	SamplerDesc samplerDesc;
	samplerDesc.minFilter = FilterMode::Linear;
	samplerDesc.magFilter = FilterMode::Linear;
	mData.sampler = own(rhi->createSampler(samplerDesc));

	Render::DescriptorSetLayoutDesc texLayoutDesc;
	texLayoutDesc.bindings.emplace_back(0, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(1, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(2, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(3, Render::DescriptorType::UniformBufferDynamic, Render::ShaderStage::Fragment);
	texLayoutDesc.bindings.emplace_back(5, Render::DescriptorType::UniformBuffer, Render::ShaderStage::Fragment);
	mainTexSetLayout = own(rhi->createDescriptorSetLayout(texLayoutDesc));
	for (auto& slot : mSlots.make()) {
		slot.mainSet = own(rhi->allocateDescriptorSet(mainTexSetLayout));
	}
	mBlur.init(static_cast<uint32_t>(mSlots.size()));

	auto mainPipelineDesc = Utils::screenPipeline(mShaders, main, { mainTexSetLayout }, "shaders/ssao.fs");
	mainPipeline = own(rhi->createGraphicsPipeline(mainPipelineDesc));

	DescriptorSetLayoutDesc gather;
	for (const int image : { 0, 1, 2, 5 }) {
		gather.bindings.emplace_back(image, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	}
	gather.bindings.emplace_back(3, DescriptorType::UniformBuffer, ShaderStage::Compute);
	gather.bindings.emplace_back(4, DescriptorType::StorageImage, ShaderStage::Compute);
	mGatherLayout = own(rhi->createDescriptorSetLayout(gather));
	mGatherShader = own(rhi->loadShader(ShaderStage::Compute, "shaders/ssao_history.cs"));
	if (mGatherShader) {
		ComputePipelineDesc desc;
		desc.compute = mGatherShader;
		desc.descriptorSetLayouts = { mGatherLayout };
		desc.pushConstantSize = 16;
		mGatherPipeline = own(rhi->createComputePipeline(desc));
	}
	for (auto& turn : mGather) {
		for (auto& slot : turn.make()) {
			slot.set = own(rhi->allocateDescriptorSet(mGatherLayout));
		}
	}

	resize(renderDataHandle);
}

void SSAOPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto& resources = *renderDataHandle.resources;
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	// As many texels as a screen 1080 lines high gives it: a quarter of the frame's each way at 4K, a half at 1080.
	const int pixels = static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH)));
	if (pixels != mSsaoPixels) {
		// Its targets asked for over another divisor: what it held let go of first, or they are refused.
		mData.mSsaoFbo.reset();
		mData.mSsaoColorBuffer.reset();
		mData.mSsaoColorBufferBlur.reset();
		mData.mHistory[0].reset();
		mData.mHistory[1].reset();
		mSsaoPixels = pixels;
	}
	screenTarget(resources, name() + ".color", mData.mSsaoColorBuffer, mData.mSsaoFbo, main, TextureFormat::R8, pixels);
	// Written by the blur's compute shader.
	TargetDesc blurred{ TextureFormat::RG16F, pixels };
	blurred.usage = TextureUsage::Sampled | TextureUsage::Storage;
	mData.mSsaoColorBufferBlur = resources.target(name() + ".blur", blurred);
	TargetDesc history{ TextureFormat::RGBA16F, pixels };
	history.usage = TextureUsage::Sampled | TextureUsage::Storage;
	mData.mHistory[0] = resources.target(name() + ".history0", history);
	mData.mHistory[1] = resources.target(name() + ".history1", history);
	mGatheredAt = -1;
	for (auto& turn : mGather) {
		for (auto& slot : turn) {
			slot.source = {};
		}
	}
	mSsaoW = (std::max)(1, screen.renderW / pixels);
	mSsaoH = (std::max)(1, screen.renderH / pixels);
	// The main set reads the G-buffer: written again along with it, new as well.
	for (auto& slot : mSlots) {
		slot.position = {};
		slot.normal = {};
	}
	renderDataHandle.frame.set(FrameId::SsaoColor, { .texture = mData.mSsaoColorBuffer, .sampler = mData.sampler });
	renderDataHandle.frame.set(FrameId::SsaoBlur, { .texture = mData.mSsaoColorBufferBlur, .sampler = mData.sampler });
}

void SSAOPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK

	auto* rhi = Engine::instance()->rhi();
	auto& slot = mSlots.now();
	const auto gPos = renderDataHandle.frame.texture(FrameId::SceneDepth);
	const auto gPosSamp = renderDataHandle.frame.sampler(FrameId::SceneDepth);
	const auto gNrm = renderDataHandle.frame.texture(FrameId::GBufferNormal);
	const auto gNrmSamp = renderDataHandle.frame.sampler(FrameId::GBufferNormal);
	// The material: which pixels are leaves and blades (sfeGBufferMaterial), what the ground round a tuft is not shaded by.
	const auto gMat = renderDataHandle.frame.texture(FrameId::GBufferMaterial);
	const auto gMatSamp = renderDataHandle.frame.sampler(FrameId::GBufferMaterial);
	if (slot.position.id != gPos.id || slot.normal.id != gNrm.id || slot.material.id != gMat.id) {
		slot.position = gPos;
		slot.normal = gNrm;
		slot.material = gMat;
		rhi->updateDescriptorSets({
			{ .set = slot.mainSet, .binding = 0, .images{ { gPos, gPosSamp } } },
			{ .set = slot.mainSet, .binding = 1, .images{ { gNrm, gNrmSamp } } },
			{ .set = slot.mainSet, .binding = 2, .images{ { gMat, gMatSamp } } },
		});
	}
	static int& frames = Params::value("AO", "frames", 32, { .help = "How many frames the ambient occlusion is gathered over "
		"(ssao_history.cs): fewer shake more, 1 none but this one.", .min = 1.f, .max = 64.f });
	const auto& graphics = renderDataHandle.graphics;
	params.power = graphics.ssaoIntensity;
	params.thinFloor = graphics.ssaoThinFloor;
	params.radius = graphics.ssaoRadius;
	params.thickness = graphics.ssaoThickness;
	// The pattern goes a step a frame only where the frames are gathered: alone it would read as flicker.
	params.frameIndex = frames > 1 ? static_cast<float>(renderDataHandle.taaFrame % 16) : 0.f;
	const auto ssaoParams = rhi->allocTransient(params);
	if (ssaoParams.buffer.id != slot.mainParamsBufferId) {
		slot.mainParamsBufferId = ssaoParams.buffer.id;
		rhi->updateDescriptorSets({ { .set = slot.mainSet, .binding = 3, .buffers{ { ssaoParams.buffer, 0, sizeof(SfeSsaoBlock) } } } });
	}

	if (renderDataHandle.cameraMatricesUBO && slot.camera.id != renderDataHandle.cameraMatricesUBO.id) {
		slot.camera = renderDataHandle.cameraMatricesUBO;
		rhi->updateDescriptorSets({
			{ .set = slot.mainSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		});
	}

	const int w = mSsaoW > 0 ? mSsaoW : (std::max)(1, Engine::instance()->getWindow()->getScreenData().renderW / mSsaoPixels);
	const int h = mSsaoH > 0 ? mSsaoH : (std::max)(1, Engine::instance()->getWindow()->getScreenData().renderH / mSsaoPixels);

	RenderPassBeginInfo beginInfo;
	beginInfo.width = w;
	beginInfo.height = h;
	beginInfo.framebuffer = mData.mSsaoFbo;
	beginInfo.renderPass = main;
	rhi->cmdBeginRenderPass(cmd, beginInfo);
	rhi->cmdBindPipeline(cmd, mainPipeline);
	const DescriptorSetHandle mainSet = slot.mainSet;
	rhi->cmdBindDescriptorSets(cmd, mainPipeline, 0, &mainSet, 1, &ssaoParams.offset, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	// The frames gathered. The last history is this frame's to take up only if it is the last frame's.
	TextureHandle found = mData.mSsaoColorBuffer;
	const auto velocity = renderDataHandle.frame.texture(FrameId::GBufferVelocity);
	if (frames > 1 && mGatherPipeline && velocity) {
		mTurn ^= 1;
		auto& now = mGather[mTurn].now();
		const TextureHandle source = found;
		const TextureHandle out = mData.mHistory[mTurn];
		const auto camera = renderDataHandle.cameraMatricesUBO;
		if (now.source.id != source.id || now.depth.id != gPos.id || now.velocity.id != velocity.id || now.out.id != out.id
			|| now.camera.id != camera.id) {
			now.source = source;
			now.depth = gPos;
			now.velocity = velocity;
			now.out = out;
			now.camera = camera;
			rhi->updateDescriptorSets({
				{ .set = now.set, .binding = 0, .images{ { source, mData.sampler } } },
				{ .set = now.set, .binding = 1, .images{ { gPos, gPosSamp } } },
				{ .set = now.set, .binding = 2, .images{ { velocity, renderDataHandle.frame.sampler(FrameId::GBufferVelocity) } } },
				{ .set = now.set, .binding = 3, .buffers{ { camera } } },
				{ .set = now.set, .binding = 4, .images{ { .texture = out } } },
				{ .set = now.set, .binding = 5, .images{ { mData.mHistory[mTurn ^ 1], mData.sampler } } },
			});
		}
		const bool fresh = mGatheredAt < 0 || renderDataHandle.taaFrame != mGatheredAt + 1;
		mGatheredAt = renderDataHandle.taaFrame;
		struct { int scale, fresh; float most, pad; } push{ mSsaoPixels, fresh ? 1 : 0, static_cast<float>(frames), 0.f };
		const DescriptorSetHandle set = now.set;
		rhi->cmdBindPipeline(cmd, mGatherPipeline);
		rhi->cmdBindDescriptorSets(cmd, mGatherPipeline, 0, &set, 1);
		rhi->cmdPushConstants(cmd, mGatherPipeline, ShaderStage::Compute, &push, sizeof(push));
		rhi->cmdDispatch(cmd, static_cast<uint32_t>((w + 15) / 16), static_cast<uint32_t>((h + 15) / 16), 1);
		found = out;
	}

	// A texel of the AO stands for the full-size pixel at mSsaoPixels times its place (ssao.fs); open sky is unoccluded.
	const BlockBlur::Inputs inputs{ .source = { found, mData.sampler }, .depth = { gPos, gPosSamp },
		.material = { gMat, gMatSamp }, .normal = { gNrm, gNrmSamp }, .camera = renderDataHandle.cameraMatricesUBO, .target = mData.mSsaoColorBufferBlur };
	mBlur.blur(cmd, rhi->frameInFlight(), inputs, { .tolPerMetre = 0.01f, .tolBase = 0.02f, .skyValue = 1.f, .scale = mSsaoPixels },
		static_cast<uint32_t>(w), static_cast<uint32_t>(h));
}
