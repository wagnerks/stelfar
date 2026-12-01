#include "SSRPass.h"

#include "assetsModule/shaderModule/ShaderBase.h"
#include "core/Engine.h"
#include "renderModule/LodRule.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "debugModule/Benchmark.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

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
	resize(renderDataHandle);

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(3, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(6, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	// One set per frame slot: what it binds alternates with the slot, and writing a set the previous
	// frame still binds costs a copy of it.
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mSets.push_back(own(rhi->allocateDescriptorSet(mLayout)));
	}

	GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), Render::VertexInputRate::PerVertex);
	pipelineDesc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
	pipelineDesc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
	pipelineDesc.topology = PrimitiveTopology::Triangles;
	pipelineDesc.cullMode = CullMode::None;
	pipelineDesc.depthStencilState.depthTest = false;
	pipelineDesc.depthStencilState.depthWrite = false;
	pipelineDesc.renderPass = mRenderPass;
	pipelineDesc.descriptorSetLayouts = { mLayout };
	pipelineDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/deferred_shading.vs"));
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/ssr.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(pipelineDesc));

	// Laid over the picture: the picture times one less the alpha, plus the colour (ssr_apply.fs).
	DescriptorSetLayoutDesc applyLayout;
	applyLayout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	applyLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	mApplyLayout = own(rhi->createDescriptorSetLayout(applyLayout));
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mApplySets.push_back(own(rhi->allocateDescriptorSet(mApplyLayout)));
	}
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
	// A texel for every second pixel each way up to 2160 lines, every fourth from there (sfeHalfSizePixels): as many as a
	// screen 1080 lines high marches. Let go of first, as the divisor it was asked over may have changed with the size.
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	mHalfFbo.reset();
	mHalf.reset();
	screenTarget(*renderDataHandle.resources, name() + ".half", mHalf, mHalfFbo, mRenderPass, TextureFormat::RGBA16F,
		static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH))));
}

void SSRPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;

	auto* rhi = Engine::instance()->rhi();
	const DescriptorSetHandle mSet = mSets[rhi->frameInFlight() % mSets.size()];
	auto& frame = renderDataHandle.frame;
	auto src = frame.texture(FrameId::Final);
	if (!src) {
		src = frame.texture(FrameId::Lit);
	}
	const auto over = mTargets.get(renderDataHandle, mOverPass);
	if (!src || !mPipeline || !mHalfFbo || !mApplyPipeline || !over) {
		return;
	}

	mParams.viewPosX = renderDataHandle.mCameraPos.x;
	mParams.viewPosY = renderDataHandle.mCameraPos.y;
	mParams.viewPosZ = renderDataHandle.mCameraPos.z;
	mParams.maxDistance = renderDataHandle.graphics.ssrDistance;
	{
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mParams.resolutionX = screen.renderW > 0 ? static_cast<float>(screen.renderW) : 1.f;
		mParams.resolutionY = screen.renderH > 0 ? static_cast<float>(screen.renderH) : 1.f;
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
		w.buffers.push_back({ params.buffer, 0, sizeof(Params) });
		writes.push_back(std::move(w));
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
	RenderPassBeginInfo beginInfo;
	beginInfo.framebuffer = mHalfFbo;
	beginInfo.renderPass = mRenderPass;
	const int stride = static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(h)));
	beginInfo.width = (std::max)(1, w / stride);
	beginInfo.height = (std::max)(1, h / stride);

	rhi->cmdBeginRenderPass(cmd, beginInfo);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &mSet, 1, &params.offset, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	const DescriptorSetHandle applySet = mApplySets[rhi->frameInFlight() % mApplySets.size()];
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
