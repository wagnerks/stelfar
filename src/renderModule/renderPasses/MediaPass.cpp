#include "MediaPass.h"
#include "VolumeLightPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Environment.h"
#include "renderModule/Media.h"
#include "renderModule/SceneLights.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
	// The pass's block as media.fs reads it: SfeMediaBlock.
#include "../../../bin/shaders/sfe_media_block.glsl"
}
using SFE::Render::SfeMediaBlock;

bool MediaPass::active(const SystemsModule::RenderData& data) {
	return data.graphics.volumetric || Media::any();
}

void MediaPass::gather(SystemsModule::RenderData&) {
	mMedia = Media::gather();
}

void MediaPass::init(SystemsModule::RenderData&) {
	auto* rhi = Engine::instance()->rhi();
	mRenderPass = own(createFinalDepthRenderPass());

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearest));

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(7, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(20, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mSets) {
		set = own(rhi->allocateDescriptorSet(mLayout));
	}

	auto desc = Utils::screenPipeline(mShaders, mRenderPass, { mLayout }, "shaders/media.fs", "shaders/atmosphere.vs");
	// The shader gives the light the fog adds and, in alpha, how much of what is behind it gets through.
	desc.blend.enabled = true;
	desc.blend.srcColor = BlendFactor::One;
	desc.blend.dstColor = BlendFactor::SrcAlpha;
	// What the application's medium hook (sfe_user_medium.glsl) reads of its own is in the user frame set, set 3.
	UserFrameSet::instance().extend(desc);
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void MediaPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	SfeMediaBlock params{};
	const auto grid = renderDataHandle.frame.texture(VolumeLightPass::kLight);
	if (!mPipeline || (mMedia.empty() && !grid)) {
		return;
	}
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	const auto position = renderDataHandle.frame.texture(FrameId::SceneDepth);
	if (!fbo || !position) {
		return;
	}
	const auto environment = Environment::map();
	params.sky = lightParams(renderDataHandle);
	params.view[0] = renderDataHandle.cameraProjection.getFar();
	params.view[1] = renderDataHandle.graphics.sunIntensity;
	const auto& lights = renderDataHandle.directional;
	if (!lights.empty()) {
		params.light[0] = lights.front().radiance.x;
		params.light[1] = lights.front().radiance.y;
		params.light[2] = lights.front().radiance.z;
	}
	params.light[3] = grid ? renderDataHandle.graphics.volumetricDistance : 0.f;
	size_t others = 0;
	for (size_t i = 1; i < lights.size() && others < static_cast<size_t>(SFE::Render::kSfeMediaOtherLights); ++i, ++others) {
		const auto& l = lights[i];
		params.otherToLight[others] = SFE::Math::Vec4(l.toLight.x, l.toLight.y, l.toLight.z, 0.f);
		params.otherRadiance[others] = SFE::Math::Vec4(l.radiance.x, l.radiance.y, l.radiance.z, 0.f);
	}
	params.view[2] = static_cast<float>(others);
	std::copy(mMedia.begin(), mMedia.end(), params.media);
	params.view[3] = static_cast<float>(mMedia.size());

	auto* rhi = Engine::instance()->rhi();
	const auto block = rhi->allocTransient(params);
	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 1, .images{ { grid ? grid : position, mNearest } } },
		{ .set = set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = set, .binding = 7, .images{ { position, mNearest } } },
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { environment.texture ? environment.texture : position, environment.texture ? environment.sampler : SamplerHandle(mNearest) } } },
	});

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = mRenderPass;
	begin.framebuffer = fbo;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1, &block.offset, 1);
	// The application's frame data, after the pass's own set (UserFrameSet::bind).
	UserFrameSet::instance().bind(cmd, mPipeline);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}
