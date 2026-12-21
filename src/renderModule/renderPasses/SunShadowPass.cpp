#include "SunShadowPass.h"

#include <algorithm>
#include <cstddef>

#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "renderModule/LodRule.h"
#include "renderModule/Utils.h"
#include "renderModule/renderPasses/LightingPass.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

// 8 a pixel is 128 a block, against the 12 the scene's cascades ask for at each pixel alone; the blur's tolerance is
// the AO's (SSAOPass); no contact shadow; the least radius the cascades' filter had; leaves shadowed or not.
SunShadowPass::Settings SunShadowPass::settings{ 8.f, 0.01f, 0.f, 0.05f, 1.5f, 0.f };

namespace SFE::Render::RenderPasses {
namespace {
	// Numbers to tune (Params), bound once and for good: the settings are static.
	const bool kSettingsBound = [] {
		Params::bind("Shadows", "samples", SunShadowPass::settings.samples, { .help = "The samples of the filter's disk at "
			"each pixel; a 4x4 block of pixels has sixteen times as many.", .min = 4.f, .max = 16.f });
		Params::bind("Shadows", "blur tolerance", SunShadowPass::settings.tolerance, { .help = "Metres off the centre's "
			"plane, a metre from the eye, past which a texel counts for little in the blur." });
		Params::bind("Shadows", "contact length", SunShadowPass::settings.contactLength, { .help = "Metres the contact "
			"shadow walks toward the sun through what is drawn, for what stands off a surface by less than the cascades "
			"can tell (sun_shadow.fs); 0 none.", .min = 0.f, .max = 1.f });
		Params::bind("Shadows", "contact thickness", SunShadowPass::settings.contactThickness, { .help = "Metres what the "
			"contact shadow's walk meets is taken to be thick behind what is drawn of it; behind more it passes behind "
			"it.", .min = 0.005f, .max = 0.5f });
		Params::bind("Shadows", "least texels", SunShadowPass::settings.leastTexels, { .help = "The least radius of the "
			"cascades' filter, texels: smaller is sharper, until the map's texels show as stairs along a shadow's edge.",
			.min = 0.5f, .max = 6.f });
		Params::bind("Shadows", "foliage through", SunShadowPass::settings.foliageThrough, { .help = "Metres of foliage "
			"over which the sun dies in it: a leaf takes exp(-d / this) of the sun, d the metres the shadow map keeps of "
			"what stands before it towards the sun, so a clump of crossed cards is lit as a body, not cut by its own cards' "
			"shadows (sfe_sun_shadow.glsl); 0, a leaf is shadowed or not as anything else is.", .min = 0.f, .max = 2.f });
		return true;
	}();

	Held<PipelineHandle> fullScreenPipeline(std::vector<Held<ShaderModuleHandle>>& mShaders, RenderPassHandle pass, DescriptorSetLayoutHandle setLayout, const char* fragment) {
		auto* rhi = Engine::instance()->rhi();
		GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
		desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
		desc.topology = PrimitiveTopology::Triangles;
		desc.cullMode = CullMode::None;
		desc.renderPass = pass;
		desc.descriptorSetLayouts = { setLayout };
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/fullscreen.vs"));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, fragment));
		return own(rhi->createGraphicsPipeline(desc));
	}

	// A target of `format` cleared to lit (and, the blur's, to nothing drawn).
	Held<RenderPassHandle> litTarget(const TextureFormat format) {
		RenderPassDesc desc;
		desc.colorAttachmentCount = 1;
		desc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
		desc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
		desc.colorAttachments[0].clearColor = { 0.f, 0.f, 0.f, 0.f };
		desc.colorAttachments[0].format = format;
		return own(Engine::instance()->rhi()->createRenderPass(desc));
	}
}
}

void SunShadowPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	mMaskPass = litTarget(TextureFormat::R8);
	mBlurPass = litTarget(TextureFormat::RG16F);

	SamplerDesc samplerDesc;
	samplerDesc.minFilter = FilterMode::Nearest;
	samplerDesc.magFilter = FilterMode::Nearest;
	mSampler = own(rhi->createSampler(samplerDesc));

	// sun_shadow.fs: the depth, the normals, the material, the camera; the cascades' depth, their block and matrices;
	// its own block.
	DescriptorSetLayoutDesc maskDesc;
	maskDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(3, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(5, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(6, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	maskDesc.bindings.emplace_back(7, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	mMaskSetLayout = own(rhi->createDescriptorSetLayout(maskDesc));

	mSlots.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& slot : mSlots) {
		slot.maskSet = own(rhi->allocateDescriptorSet(mMaskSetLayout));
	}
	mBlur.init(static_cast<uint32_t>(mSlots.size()));

	mMaskPipeline = fullScreenPipeline(mShaders, mMaskPass, mMaskSetLayout, "shaders/sun_shadow.fs");

	resize(renderDataHandle);
}

void SunShadowPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// A texel for every pixel up to 2160 lines, every second each way from there (sfeFullSizePixels): as many as a
	// screen 1080 lines high has. The lighting brings it back to each pixel by depth (deferred_shading.fs, upsampled).
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const int pixels = static_cast<int>(LodRule::sfeFullSizePixels(static_cast<float>(screen.renderH)));
	Utils::screenTarget("Sun shadow mask", mMask, mMaskFbo, mMaskPass, TextureFormat::R8, pixels);
	// Written by the blur's compute shader; a framebuffer only to be cleared to lit where there is no sun.
	auto* rhi = Engine::instance()->rhi();
	mBlurredFbo.reset();
	mBlurred.reset();
	TextureDesc blurred;
	blurred.width = static_cast<uint32_t>((std::max)(1, screen.renderW / pixels));
	blurred.height = static_cast<uint32_t>((std::max)(1, screen.renderH / pixels));
	blurred.format = TextureFormat::RG16F;
	blurred.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::Storage;
	blurred.debugName = "Sun shadow blurred";
	mBlurred = own(rhi->createTexture(blurred));
	FramebufferDesc fb;
	fb.width = blurred.width;
	fb.height = blurred.height;
	fb.renderPass = mBlurPass;
	fb.colorAttachments = { { mBlurred } };
	mBlurredFbo = own(rhi->createFramebuffer(fb));
	// The mask's set reads the G-buffer: written again along with it, new as well.
	for (auto& slot : mSlots) {
		slot.depth = {};
	}
	renderDataHandle.frame.set(kMask, { .texture = mBlurred, .sampler = mSampler });
}

void SunShadowPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK

	auto* rhi = Engine::instance()->rhi();
	auto& frame = renderDataHandle.frame;
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const int pixels = static_cast<int>(LodRule::sfeFullSizePixels(static_cast<float>(screen.renderH)));
	RenderPassBeginInfo begin;
	begin.width = (std::max)(1, screen.renderW / pixels);
	begin.height = (std::max)(1, screen.renderH / pixels);
	begin.renderPass = mBlurPass;
	begin.framebuffer = mBlurredFbo;

	const auto* csm = frame.data<CsmFrame>(FrameId::Csm);
	const auto csmDepth = frame.texture(FrameId::ShadowCsmDepth);
	if (!csm || csm->shadowCascadeLevels.empty() || !csmDepth || !renderDataHandle.cameraMatricesUBO) {
		// No sun to cast one: lit all over, as the target is cleared.
		rhi->cmdBeginRenderPass(cmd, begin);
		rhi->cmdEndRenderPass(cmd);
		return;
	}

	auto& slot = mSlots[rhi->frameInFlight() % mSlots.size()];
	const auto depth = frame.texture(FrameId::SceneDepth);
	const auto normal = frame.texture(FrameId::GBufferNormal);
	const auto material = frame.texture(FrameId::GBufferMaterial);
	std::vector<WriteDescriptor> writes;
	if (slot.depth.id != depth.id || slot.normal.id != normal.id || slot.material.id != material.id || slot.csmDepth.id != csmDepth.id) {
		slot.depth = depth;
		slot.normal = normal;
		slot.material = material;
		slot.csmDepth = csmDepth;
		const auto depthSampler = frame.sampler(FrameId::SceneDepth);
		const auto materialSampler = frame.sampler(FrameId::GBufferMaterial);
		writes.push_back({ .set = slot.maskSet, .binding = 0, .images{ { depth, depthSampler } } });
		writes.push_back({ .set = slot.maskSet, .binding = 1, .images{ { normal, frame.sampler(FrameId::GBufferNormal) } } });
		writes.push_back({ .set = slot.maskSet, .binding = 2, .images{ { material, materialSampler } } });
		writes.push_back({ .set = slot.maskSet, .binding = 4, .images{ { csmDepth, frame.sampler(FrameId::ShadowCsmDepth) } } });
	}
	if (slot.camera.id != renderDataHandle.cameraMatricesUBO.id) {
		slot.camera = renderDataHandle.cameraMatricesUBO;
		writes.push_back({ .set = slot.maskSet, .binding = 3, .buffers{ { slot.camera } } });
	}

	// The lighting's own block (it fills it again for itself), but for the samples.
	SfeSunShadow block{};
	LightingPass::fillCascadedShadows(renderDataHandle, *csm, block);
	for (auto& cascade : block.data) {
		cascade.cascade.w = settings.samples;
	}
	const auto shadows = rhi->allocTransient(block);
	const auto matrices = Utils::allocMatrices(csm->lightSpaceMatrices, CsmFrame::kMaxCascades);
	const auto params = rhi->allocTransient(SfeSunShadowPass{ .tolerance = (std::max)(settings.tolerance, 1e-4f),
		.contactLength = (std::max)(settings.contactLength, 0.f), .contactThickness = (std::max)(settings.contactThickness, 1e-3f),
		.leastTexels = (std::max)(settings.leastTexels, 0.25f), .foliageThrough = (std::max)(settings.foliageThrough, 0.f) });
	if (slot.shadows.id != shadows.buffer.id) {
		slot.shadows = shadows.buffer;
		writes.push_back({ .set = slot.maskSet, .binding = 5, .buffers{ { shadows.buffer, 0, sizeof(block) } } });
	}
	if (slot.matrices.id != matrices.buffer.id) {
		slot.matrices = matrices.buffer;
		writes.push_back({ .set = slot.maskSet, .binding = 6, .buffers{ { matrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } });
	}
	if (slot.params.id != params.buffer.id) {
		slot.params = params.buffer;
		writes.push_back({ .set = slot.maskSet, .binding = 7, .buffers{ { params.buffer, 0, sizeof(SfeSunShadowPass) } } });
	}
	if (!writes.empty()) {
		rhi->updateDescriptorSets(writes);
	}

	RenderPassBeginInfo maskBegin = begin;
	maskBegin.renderPass = mMaskPass;
	maskBegin.framebuffer = mMaskFbo;
	rhi->cmdBeginRenderPass(cmd, maskBegin);
	rhi->cmdBindPipeline(cmd, mMaskPipeline);
	// The dynamic offsets in binding order: 5, 6, 7.
	const uint32_t maskOffsets[] = { shadows.offset, matrices.offset, params.offset };
	const DescriptorSetHandle maskSet = slot.maskSet;
	rhi->cmdBindDescriptorSets(cmd, mMaskPipeline, 0, &maskSet, 1, maskOffsets, 3);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	// The mask's sixteen turns of the disk put back together, lit where nothing was drawn.
	const float tolerance = (std::max)(settings.tolerance, 1e-4f);
	const BlockBlur::Inputs inputs{ .source = { mMask, mSampler }, .depth = { depth, frame.sampler(FrameId::SceneDepth) },
		.material = { material, frame.sampler(FrameId::GBufferMaterial) }, .normal = { normal, frame.sampler(FrameId::GBufferNormal) }, .camera = renderDataHandle.cameraMatricesUBO,
		.target = mBlurred };
	mBlur.blur(cmd, rhi->frameInFlight(), inputs, { .tolPerMetre = tolerance, .tolBase = 2.f * tolerance, .skyValue = 0.f, .scale = pixels },
		static_cast<uint32_t>(begin.width), static_cast<uint32_t>(begin.height));
}
