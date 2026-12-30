#include "SceneDepthPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/PerFrame.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

void SceneDepthPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearest));

	RenderPassDesc passDesc;
	passDesc.colorAttachmentCount = 1;
	passDesc.colorAttachments[0] = { AttachmentLoadOp::DontCare, AttachmentStoreOp::Store, { 1.f, 0.f, 0.f, 0.f }, TextureFormat::R32F };
	mRenderPass = own(rhi->createRenderPass(passDesc));
	resize(renderDataHandle);

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSets = frameSets(mLayout);

	auto desc = Utils::screenPipeline(mShaders, mRenderPass, { mLayout }, "shaders/scene_depth.fs");
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void SceneDepthPass::resize(SystemsModule::RenderData&) {
	// Read beside the drawing too, by the ambient occlusion and the sky cover's rays.
	Utils::screenTarget("Scene depth", mDepth, mFbo, mRenderPass, TextureFormat::R32F, 1, false, TextureUsage::Beside);
}

void SceneDepthPass::render(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto* rhi = Engine::instance()->rhi();
	const auto depth = renderDataHandle.frame.texture(FrameId::GBufferDepth);
	if (!depth || !mPipeline) {
		return;
	}
	const auto set = mSets.now();
	rhi->updateDescriptorSets({ { .set = set, .binding = 0, .images{ { depth, mNearest } } } });

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.framebuffer = mFbo;
	begin.renderPass = mRenderPass;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, set.address(), 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	renderDataHandle.frame.set(FrameId::SceneDepth, { .texture = mDepth, .sampler = mNearest });
}
