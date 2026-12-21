#include "EnvironmentPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Environment.h"
#include "renderModule/SceneLights.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

void EnvironmentPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	mRenderPass = own(createFinalDepthRenderPass());

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(20, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mSets) {
		set = own(rhi->allocateDescriptorSet(mLayout));
	}

	auto desc = Utils::screenPipeline(mShaders, mRenderPass, { mLayout }, "shaders/environment.fs", "shaders/atmosphere.vs");
	desc.depthStencilState.depthTest = true;
	desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	mPipeline = own(rhi->createGraphicsPipeline(desc));

}

void EnvironmentPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	const auto environment = Environment::map();
	if (!mPipeline || !environment.texture) {
		return;
	}
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	if (!fbo) {
		return;
	}
	SfeEnvironmentBlock params{};
	params.sky = lightParams(renderDataHandle);
	params.gain = Math::Vec4(renderDataHandle.graphics.sunIntensity, 0.f, 0.f, 0.f);
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto block = rhi->allocTransient(params);
	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { environment.texture, environment.sampler } } },
	});

	RenderPassBeginInfo begin;
	begin.renderPass = mRenderPass;
	begin.framebuffer = fbo;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1, &block.offset, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}
