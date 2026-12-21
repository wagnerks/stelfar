#include "SSAOPass.h"

#include <algorithm>

#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Engine.h"
#include "renderModule/LodRule.h"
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
	mSlots.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& slot : mSlots) {
		slot.mainSet = own(rhi->allocateDescriptorSet(mainTexSetLayout));
	}
	mBlur.init(static_cast<uint32_t>(mSlots.size()));

	GraphicsPipelineDesc mainPipelineDesc;
	Render::VertexLayoutDesc& layout = mainPipelineDesc.layout;
	layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), Render::VertexInputRate::PerVertex);
	layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
	layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
	mainPipelineDesc.topology = PrimitiveTopology::Triangles;
	mainPipelineDesc.cullMode = CullMode::None;
	mainPipelineDesc.renderPass = main;
	mainPipelineDesc.descriptorSetLayouts = { mainTexSetLayout };
	mainPipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/fullscreen.vs"));
	mainPipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/ssao.fs"));
	mainPipeline = own(rhi->createGraphicsPipeline(mainPipelineDesc));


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
		mSsaoPixels = pixels;
	}
	screenTarget(resources, name() + ".color", mData.mSsaoColorBuffer, mData.mSsaoFbo, main, TextureFormat::R8, pixels);
	// Written by the blur's compute shader.
	TargetDesc blurred{ TextureFormat::RG16F, pixels };
	blurred.usage = TextureUsage::Sampled | TextureUsage::Storage;
	mData.mSsaoColorBufferBlur = resources.target(name() + ".blur", blurred);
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
	auto& slot = mSlots[rhi->frameInFlight() % mSlots.size()];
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
	// Without TAA there is nothing to average the rotation, so a moving pattern would only
	// read as flicker -- hold it still in that case.
	const auto& graphics = renderDataHandle.graphics;
	params.power = graphics.ssaoIntensity;
	params.foliageFloor = graphics.ssaoFoliageFloor;
	params.radius = graphics.ssaoRadius;
	params.thickness = graphics.ssaoThickness;
	params.frameIndex = renderDataHandle.graphics.taa ? static_cast<float>(renderDataHandle.taaFrame % 8) : 0.f;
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

	// A texel of the AO stands for the full-size pixel at mSsaoPixels times its place (ssao.fs); open sky is unoccluded.
	const BlockBlur::Inputs inputs{ .source = { mData.mSsaoColorBuffer, mData.sampler }, .depth = { gPos, gPosSamp },
		.material = { gMat, gMatSamp }, .normal = { gNrm, gNrmSamp }, .camera = renderDataHandle.cameraMatricesUBO, .target = mData.mSsaoColorBufferBlur };
	mBlur.blur(cmd, rhi->frameInFlight(), inputs, { .tolPerMetre = 0.01f, .tolBase = 0.02f, .skyValue = 1.f, .scale = mSsaoPixels },
		static_cast<uint32_t>(w), static_cast<uint32_t>(h));
}
