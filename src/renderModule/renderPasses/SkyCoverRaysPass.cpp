#include "SkyCoverRaysPass.h"

#include <algorithm>
#include <cstddef>

#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/LodRule.h"
#include "renderModule/PerFrame.h"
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

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	nearest.addressU = AddressMode::ClampToEdge;
	nearest.addressV = AddressMode::ClampToEdge;
	mNearest = own(rhi->createSampler(nearest));

	DescriptorSetLayoutDesc layoutDesc;
	for (const uint32_t image : { 0u, 1u, 2u }) {
		layoutDesc.bindings.emplace_back(image, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	}
	layoutDesc.bindings.emplace_back(3, DescriptorType::StorageImage, ShaderStage::Compute);
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Compute);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));

	const auto make = [&](Walk& walk, const char* shader) {
		for (auto& slot : walk.slots.make()) {
			slot.set = own(rhi->allocateDescriptorSet(mLayout));
		}
		ComputePipelineDesc desc;
		desc.compute = keep(mShaders, rhi->loadShader(ShaderStage::Compute, shader));
		desc.descriptorSetLayouts = { mLayout };
		desc.pushConstantSize = sizeof(SfeSkyCoverMap);
		if (desc.compute) {
			walk.pipeline = own(rhi->createComputePipeline(desc));
		}
	};
	make(mRays, "shaders/sky_cover_rays.cs");
	make(mOwn, "shaders/sky_cover_own.cs");

	resize(renderDataHandle);
}

void SkyCoverRaysPass::resize(SystemsModule::RenderData& renderDataHandle) {
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	// A texel for every second pixel each way up to 2160 lines, every fourth from there (sfeHalfSizePixels): as many rays
	// as a screen 1080 lines high walks. Let go of first, as the divisor it was asked over may have changed with the size.
	mRays.target.reset();
	TargetDesc rays{ TextureFormat::RGBA32UI, static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH))) };
	rays.usage = TextureUsage::Sampled | TextureUsage::Storage;
	mRays.target = renderDataHandle.resources->target(name() + ".rays", rays);
	TargetDesc ownWalk{ TextureFormat::R16F };
	ownWalk.usage = TextureUsage::Sampled | TextureUsage::Storage;
	mOwn.target = renderDataHandle.resources->target(name() + ".own", ownWalk);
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
	if (!cover || !depth || !normal || !map || !renderDataHandle.cameraMatricesUBO || !mRays.pipeline || !mOwn.pipeline) {
		return;
	}

	SfeSkyCoverMap push{};
	push.matrix = cover->matrix();
	push.cover[0] = cover->lift();
	const auto dispatch = [&](Walk& walk, const int width, const int height, const int acrossGroup, const int downGroup) {
		auto& slot = walk.slots.now();
		const TextureHandle out = walk.target;
		if (slot.depth.id != depth.id || slot.normal.id != normal.id || slot.map.id != map.id || slot.out.id != out.id
			|| slot.camera.id != renderDataHandle.cameraMatricesUBO.id) {
			slot.depth = depth;
			slot.normal = normal;
			slot.map = map;
			slot.out = out;
			slot.camera = renderDataHandle.cameraMatricesUBO;
			rhi->updateDescriptorSets({
				{ .set = slot.set, .binding = 0, .images{ { depth, frame.sampler(FrameId::SceneDepth) } } },
				{ .set = slot.set, .binding = 1, .images{ { normal, frame.sampler(FrameId::GBufferNormal) } } },
				{ .set = slot.set, .binding = 2, .images{ { map, frame.sampler(SkyCoverPass::kMap) } } },
				{ .set = slot.set, .binding = 3, .images{ { .texture = out } } },
				{ .set = slot.set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
			});
		}
		rhi->cmdBindPipeline(cmd, walk.pipeline);
		const DescriptorSetHandle set = slot.set;
		rhi->cmdBindDescriptorSets(cmd, walk.pipeline, 0, &set, 1);
		rhi->cmdPushConstants(cmd, walk.pipeline, ShaderStage::Compute, &push, sizeof(push));
		rhi->cmdDispatch(cmd, static_cast<uint32_t>((width + acrossGroup - 1) / acrossGroup), static_cast<uint32_t>((height + downGroup - 1) / downGroup), 1);
	};
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const int stride = static_cast<int>(LodRule::sfeHalfSizePixels(static_cast<float>(screen.renderH)));
	// The shaders' work groups.
	dispatch(mRays, (std::max)(1, screen.renderW / stride), (std::max)(1, screen.renderH / stride), 8, 8);
	dispatch(mOwn, (std::max)(1, screen.renderW), (std::max)(1, screen.renderH), 32, 16);
	frame.set(kRays, { .texture = mRays.target, .sampler = mNearest });
	frame.set(kOwn, { .texture = mOwn.target, .sampler = mNearest });
}
