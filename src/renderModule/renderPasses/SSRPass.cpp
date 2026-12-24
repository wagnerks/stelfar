#include "SSRPass.h"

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

namespace {
	// The picture's pixels, each way, a texel of the march stands for: a texel for every second pixel up to 2160 lines, every
	// fourth from there (sfeHalfSizePixels), as many as a screen 1080 lines high marches, unless told.
	int stridePixels() {
		static const int& asked = SFE::Params::value("Graphics", "ssr pixels", 0, { .help = "How many of the picture's pixels, "
			"each way, a texel of the screen-space reflections stands for: 1 the sharpest, a mirror's own edges, and the dearest; "
			"0 by the picture's height, 2 up to 2160 lines and 4 from there.", .min = 0.f, .max = 8.f });
		return asked > 0 ? asked
			: static_cast<int>(SFE::Render::LodRule::sfeHalfSizePixels(static_cast<float>(SFE::Engine::instance()->getWindow()->getScreenData().renderH)));
	}

	// What mirrors less than this share of the light is not marched for.
	float faintest() {
		static const float& cut = SFE::Params::value("Graphics", "ssr faintest", 0.018f, { .help = "What mirrors less than this "
			"share of a clear picture is not marched for in the screen-space reflections: a wet wall seen head on mirrors 0.02 to 0.04 "
			"of it, which shows only of something bright, a lamp. Lower marches for more of the picture.", .min = 0.001f, .max = 0.2f });
		return cut;
	}
}

void SSRPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SamplerDesc samplerDesc;
	samplerDesc.minFilter = FilterMode::Linear;
	samplerDesc.magFilter = FilterMode::Linear;
	mSampler = own(rhi->createSampler(samplerDesc));

	RenderPassDesc rpDesc;
	rpDesc.colorAttachmentCount = 1;
	rpDesc.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	rpDesc.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	rpDesc.colorAttachments[0].format = TextureFormat::RGBA16F;
	mRenderPass = own(rhi->createRenderPass(rpDesc));
	rpDesc.colorAttachments[0].format = TextureFormat::RG32F;
	mRangePass = own(rhi->createRenderPass(rpDesc));
	resize(renderDataHandle);

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(3, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(6, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(7, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, static_cast<uint32_t>(kBlurs));
	layoutDesc.bindings.emplace_back(8, DescriptorType::CombinedImageSampler, ShaderStage::Fragment, static_cast<uint32_t>(kRanges));
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	// One set per frame slot: what it binds alternates with the slot, and writing a set the previous
	// frame still binds costs a copy of it.
	mSets = frameSets(mLayout);

	auto pipelineDesc = Utils::screenPipeline(mShaders, mRenderPass, { mLayout }, "shaders/ssr.fs");
	mPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));

	DescriptorSetLayoutDesc blurLayout;
	blurLayout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mBlurLayout = own(rhi->createDescriptorSetLayout(blurLayout));
	for (auto& sets : mBlurSets) {
		sets = frameSets(mBlurLayout);
	}
	mBlurPipeline = own(rhi->createGraphicsPipeline(Utils::screenPipeline(mShaders, mRenderPass, { mBlurLayout }, "shaders/glow_down.fs")));
	for (auto& sets : mRangeSets) {
		sets = frameSets(mBlurLayout);
	}
	mRangePipeline = own(rhi->createGraphicsPipeline(Utils::screenPipeline(mShaders, mRangePass, { mBlurLayout }, "shaders/depth_range.fs")));

	// Laid over the picture: the picture times one less the alpha, plus the colour (ssr_apply.fs).
	DescriptorSetLayoutDesc applyLayout;
	applyLayout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	mApplyLayout = own(rhi->createDescriptorSetLayout(applyLayout));
	mApplySets = frameSets(mApplyLayout);
	mOverPass = own(createFinalDepthRenderPass());
	pipelineDesc.renderPass = mOverPass;
	pipelineDesc.descriptorSetLayouts = { mApplyLayout };
	pipelineDesc.blend.enabled = true;
	pipelineDesc.blend.srcColor = BlendFactor::One;
	pipelineDesc.blend.dstColor = BlendFactor::OneMinusSrcAlpha;
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/ssr_apply.fs"));
	mApplyPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));
}

void SSRPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// Let go of first, as the divisor it was asked over may have changed with the size.
	const int stride = stridePixels();
	mParams.stride = static_cast<float>(stride);
	mHalfFbo.reset();
	mHalf.reset();
	screenTarget(*renderDataHandle.resources, name() + ".half", mHalf, mHalfFbo, mRenderPass, TextureFormat::RGBA16F, stride);
	for (size_t i = 0; i < kBlurs; ++i) {
		mBlurredFbo[i].reset();
		mBlurred[i].reset();
		screenTarget(*renderDataHandle.resources, name() + ".blurred" + std::to_string(i), mBlurred[i], mBlurredFbo[i], mRenderPass, TextureFormat::RGBA16F, 4 << i);
	}
	for (size_t i = 0; i < kRanges; ++i) {
		mRangeFbo[i].reset();
		mRanges[i].reset();
		screenTarget(*renderDataHandle.resources, name() + ".range" + std::to_string(i), mRanges[i], mRangeFbo[i], mRangePass, TextureFormat::RG32F, 2 << i);
	}
}

void SSRPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;

	auto* rhi = Engine::instance()->rhi();
	if (mParams.stride != static_cast<float>(stridePixels())) {
		resize(renderDataHandle);
	}
	const DescriptorSetHandle mSet = mSets.now();
	auto& frame = renderDataHandle.frame;
	auto src = frame.texture(FrameId::Final);
	if (!src) {
		src = frame.texture(FrameId::Lit);
	}
	const auto over = mTargets.get(renderDataHandle, mOverPass);
	if (!src || !mPipeline || !mHalfFbo || !mApplyPipeline || !over) {
		return;
	}

	mParams.viewPos = renderDataHandle.mCameraPos;
	mParams.maxDistance = renderDataHandle.graphics.ssrDistance;
	mParams.faintest = faintest();
	{
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mParams.resolution.x = screen.renderW > 0 ? static_cast<float>(screen.renderW) : 1.f;
		mParams.resolution.y = screen.renderH > 0 ? static_cast<float>(screen.renderH) : 1.f;
	}
	const auto params = rhi->allocTransient(mParams);

	std::vector<WriteDescriptor> writes;
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 0;
		w.images.push_back({ frame.texture(FrameId::SceneDepth), frame.sampler(FrameId::SceneDepth) });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 6;
		w.images.push_back({ frame.texture(FrameId::GBufferMaterial), frame.sampler(FrameId::GBufferMaterial) });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 1;
		w.images.push_back({ frame.texture(FrameId::GBufferNormal), frame.sampler(FrameId::GBufferNormal) });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 2;
		w.images.push_back({ frame.texture(FrameId::GBufferAlbedo), frame.sampler(FrameId::GBufferAlbedo) });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 4;
		w.images.push_back({ src, mSampler });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 3;
		w.buffers.push_back({ params.buffer, 0, sizeof(SfeSsrBlock) });
		writes.push_back(std::move(w));
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 7;
		for (const auto& level : mBlurred) {
			w.images.push_back({ level, mSampler });
		}
		writes.push_back(std::move(w));
	}
	for (size_t i = 0; i < kBlurs; ++i) {
		writes.push_back({ .set = mBlurSets[i].now(), .binding = 0, .images{ { i == 0 ? src : mBlurred[i - 1].get(), mSampler } } });
	}
	{
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 8;
		for (const auto& level : mRanges) {
			w.images.push_back({ level, frame.sampler(FrameId::SceneDepth) });
		}
		writes.push_back(std::move(w));
	}
	for (size_t i = 0; i < kRanges; ++i) {
		writes.push_back({ .set = mRangeSets[i].now(), .binding = 0,
			.images{ { i == 0 ? frame.texture(FrameId::SceneDepth) : mRanges[i - 1].get(), frame.sampler(FrameId::SceneDepth) } } });
	}
	if (renderDataHandle.cameraMatricesUBO) {
		WriteDescriptor w{};
		w.set = mSet;
		w.binding = 5;
		w.buffers.push_back({ renderDataHandle.cameraMatricesUBO });
		writes.push_back(std::move(w));
	}
	rhi->updateDescriptorSets(writes);

	const int w = Engine::instance()->getWindow()->getScreenData().renderW;
	const int h = Engine::instance()->getWindow()->getScreenData().renderH;
	// A picture's levels, each made of the one before over the whole of it.
	const auto levels = [&](const auto& framebuffers, const auto& sets, const RenderPassHandle pass, const PipelineHandle pipeline, const int first) {
		for (size_t i = 0; i < framebuffers.size(); ++i) {
			RenderPassBeginInfo info;
			info.framebuffer = framebuffers[i];
			info.renderPass = pass;
			info.width = (std::max)(1, w / (first << i));
			info.height = (std::max)(1, h / (first << i));
			const DescriptorSetHandle set = sets[i].now();
			rhi->cmdBeginRenderPass(cmd, info);
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1, nullptr, 0);
			Utils::renderQuad(cmd);
			rhi->cmdEndRenderPass(cmd);
		}
	};
	levels(mBlurredFbo, mBlurSets, mRenderPass, mBlurPipeline, 4);
	levels(mRangeFbo, mRangeSets, mRangePass, mRangePipeline, 2);
	RenderPassBeginInfo beginInfo;
	beginInfo.framebuffer = mHalfFbo;
	beginInfo.renderPass = mRenderPass;
	const int stride = static_cast<int>(mParams.stride);
	beginInfo.width = (std::max)(1, w / stride);
	beginInfo.height = (std::max)(1, h / stride);

	rhi->cmdBeginRenderPass(cmd, beginInfo);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &mSet, 1, &params.offset, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	const DescriptorSetHandle applySet = mApplySets.now();
	std::vector<WriteDescriptor> applyWrites = {
		{ .set = applySet, .binding = 0, .images{ { mHalf, mSampler } } },
		{ .set = applySet, .binding = 1, .images{ { frame.texture(FrameId::SceneDepth), frame.sampler(FrameId::SceneDepth) } } },
		{ .set = applySet, .binding = 2, .images{ { frame.texture(FrameId::GBufferAlbedo), frame.sampler(FrameId::GBufferAlbedo) } } },
	};
	if (renderDataHandle.cameraMatricesUBO) {
		applyWrites.push_back({ .set = applySet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } });
	}
	rhi->updateDescriptorSets(applyWrites);
	RenderPassBeginInfo overInfo;
	overInfo.framebuffer = over;
	overInfo.renderPass = mOverPass;
	overInfo.width = w;
	overInfo.height = h;
	rhi->cmdBeginRenderPass(cmd, overInfo);
	rhi->cmdBindPipeline(cmd, mApplyPipeline);
	rhi->cmdBindDescriptorSets(cmd, mApplyPipeline, 0, &applySet, 1, nullptr, 0);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}
