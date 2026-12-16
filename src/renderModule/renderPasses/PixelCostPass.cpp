#include "PixelCostPass.h"

#include <algorithm>
#include <cstddef>

#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/shaderModule/ShaderReloads.h"
#include "core/Engine.h"
#include "logsModule/logger.h"
#include "renderModule/PixelCost.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "rhi/GraphicsBackend.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render;
using namespace SFE::Render::RenderPasses;

namespace {
	// pixel_cost_clear.cs's work group, and the words each of its threads clears.
	constexpr uint32_t kGroup = 256;
	constexpr uint32_t kWordsAThread = 16;
	// A region's head: its width, its height and two words more, before its pixels.
	constexpr uint32_t kHeadWords = 4;
	// Where a region may start: past what any device asks a storage buffer's offset to be a multiple of.
	constexpr size_t kAlign = 256;
}

PixelCostPass::~PixelCostPass() {
	if (auto* engine = Engine::instance(); engine && engine->rhi()) {
		engine->rhi()->setPixelCost({}, {});
	}
}

void PixelCostPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearest));

	RenderPassDesc viewRp;
	viewRp.colorAttachmentCount = 1;
	viewRp.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	viewRp.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	viewRp.colorAttachments[0].format = TextureFormat::RGBA8;
	mViewPass = own(rhi->createRenderPass(viewRp));

	const auto slots = (std::max)(1u, rhi->framesInFlight());
	DescriptorSetLayoutDesc viewLayout;
	viewLayout.bindings.emplace_back(0, DescriptorType::StorageBuffer, ShaderStage::Fragment);
	viewLayout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mViewLayout = own(rhi->createDescriptorSetLayout(viewLayout));
	for (uint32_t i = 0; i < slots; ++i) {
		mViewSets.push_back(own(rhi->allocateDescriptorSet(mViewLayout)));
	}
	{
		GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, position)), false);
		desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<std::uint32_t>(offsetof(Vertex2D, texCoords)), false);
		desc.topology = PrimitiveTopology::Triangles;
		desc.cullMode = CullMode::None;
		desc.depthStencilState.depthTest = false;
		desc.depthStencilState.depthWrite = false;
		desc.renderPass = mViewPass;
		desc.descriptorSetLayouts = { mViewLayout };
		desc.pushConstantSize = sizeof(SfePixelCostView);
		desc.pushConstantStages = ShaderStage::Fragment;
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/deferred_shading.vs"));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/pixel_cost_view.fs"));
		if (desc.shaders.vertex && desc.shaders.fragment) {
			mViewPipeline = own(rhi->createGraphicsPipeline(desc));
		}
	}

	DescriptorSetLayoutDesc clearLayout;
	clearLayout.bindings.emplace_back(0, DescriptorType::StorageBuffer, ShaderStage::Compute);
	mClearLayout = own(rhi->createDescriptorSetLayout(clearLayout));
	for (uint32_t i = 0; i < slots; ++i) {
		mClearSets.push_back(own(rhi->allocateDescriptorSet(mClearLayout)));
	}
	if (const auto shader = keep(mShaders, rhi->loadShader(ShaderStage::Compute, "shaders/pixel_cost_clear.cs"))) {
		ComputePipelineDesc desc;
		desc.compute = shader;
		desc.descriptorSetLayouts = { mClearLayout };
		desc.pushConstantSize = sizeof(SfePixelCostClear);
		mClearPipeline = own(rhi->createComputePipeline(desc));
	}
	resize(renderDataHandle);
}

void PixelCostPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// After Final: at the resolved picture's size, as what it shows over.
	screenTarget(*renderDataHandle.resources, name() + ".view", mView, mViewFbo, mViewPass, TextureFormat::RGBA8, 1, true);
}

void PixelCostPass::makeCost(const uint32_t width, const uint32_t height) {
	if (mCost && width == mCostWidth && height == mCostHeight) {
		return;
	}
	mRegions.clear();
	size_t end = 0;
	const auto add = [&](const uint32_t w, const uint32_t h) {
		PixelCostRegion region;
		region.width = w;
		region.height = h;
		region.offset = (end + kAlign - 1) / kAlign * kAlign;
		region.size = (kHeadWords + static_cast<size_t>(w) * h) * sizeof(uint32_t);
		end = region.offset + region.size;
		mRegions.push_back(region);
	};
	add(0, 0);
	for (uint32_t level = 0; level < kLevels; ++level) {
		add((std::max)(1u, width >> level), (std::max)(1u, height >> level));
	}
	// Room for the largest region past each region's start: on Vulkan each is bound with that range (setPixelCost).
	size_t largest = 0;
	for (const auto& region : mRegions) {
		largest = (std::max)(largest, region.size);
	}
	// Each region's head written, its pixels nought: as the clear leaves it, for the passes of the first frame.
	std::vector<uint32_t> words((end + largest) / sizeof(uint32_t), 0u);
	for (const auto& region : mRegions) {
		words[region.offset / sizeof(uint32_t)] = region.width;
		words[region.offset / sizeof(uint32_t) + 1] = region.height;
	}
	BufferDesc desc;
	desc.size = words.size() * sizeof(uint32_t);
	desc.usage = BufferUsage::Storage;
	desc.cpuAccess = CpuAccess::None;
	desc.debugName = "pixel cost";
	mCost = own(Engine::instance()->rhi()->createBuffer(desc, words.data()));
	mCostWidth = width;
	mCostHeight = height;
	mCleared = false;
}

void PixelCostPass::prepare(SystemsModule::RenderData&) {
	auto* rhi = Engine::instance()->rhi();
	bool retime = false;
	if (takePixelCostAsked(retime) && retime) {
		if (!rhi->shaderClock()) {
			LogsModule::Logger::LOG_WARNING("Pixel cost view: %s gives the shaders no clock, nothing timed", graphicsBackendName(rhi->backend()));
		}
		// Every shader read again, timed or no longer: what each fragment shader is changed for the view.
		rhi->reloadShaders();
		ShaderModule::countShaderReload();
	}
	if (!pixelCost().on || !rhi->shaderClock()) {
		if (mCost) {
			rhi->setPixelCost({}, {});
			mCost = {};
			mRegions.clear();
		}
		return;
	}
	// At the size the scene is drawn at, before the temporal resolve: where nearly all of a frame's pixels are worked out.
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	makeCost(static_cast<uint32_t>((std::max)(1, screen.renderW)), static_cast<uint32_t>((std::max)(1, screen.renderH)));
	// Every frame: on Vulkan this frame slot's set is written with the buffer where it held another.
	rhi->setPixelCost(mCost, mRegions);
}

void PixelCostPass::render(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd) {
	if (!mCost || !mClearPipeline || mRegions.size() != kLevels + 1) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	auto& frame = renderDataHandle.frame;
	const auto slot = rhi->frameInFlight() % mViewSets.size();
	const auto picture = frame.texture(FrameId::Final);
	// Shown once it holds a whole frame's: the first frame's buffer is as it was made, cleared after it.
	if (mCleared && picture && mViewPipeline) {
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::AllGraphics, PipelineStage::FragmentShader, AccessMask::ShaderWrite, AccessMask::ShaderRead });
		const auto set = mViewSets[slot];
		rhi->updateDescriptorSets({
			{ .set = set, .binding = 0, .buffers{ { .buffer = mCost } } },
			{ .set = set, .binding = 1, .images{ { picture, mNearest } } },
		});
		const auto now = pixelCost();
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		const auto viewWidth = static_cast<uint32_t>((std::max)(1, screen.postW));
		const auto viewHeight = static_cast<uint32_t>((std::max)(1, screen.postH));
		SfePixelCostView params{};
		params.levels = static_cast<int>(kLevels);
		params.least = now.least;
		params.most = now.most;
		params.costSize.x = static_cast<float>(mCostWidth);
		params.costSize.y = static_cast<float>(mCostHeight);
		params.viewSize.x = static_cast<float>(viewWidth);
		params.viewSize.y = static_cast<float>(viewHeight);
		for (uint32_t level = 0; level < 4; ++level) {
			params.offsets[level] = static_cast<uint32_t>(mRegions[level + 1].offset / sizeof(uint32_t));
		}
		params.offset4 = static_cast<uint32_t>(mRegions[5].offset / sizeof(uint32_t));
		RenderPassBeginInfo begin;
		begin.framebuffer = mViewFbo;
		begin.renderPass = mViewPass;
		begin.width = viewWidth;
		begin.height = viewHeight;
		rhi->cmdBeginRenderPass(cmd, begin);
		rhi->cmdBindPipeline(cmd, mViewPipeline);
		const DescriptorSetHandle sets[] = { set };
		rhi->cmdBindDescriptorSets(cmd, mViewPipeline, 0, sets, 1);
		rhi->cmdPushConstants(cmd, mViewPipeline, ShaderStage::Fragment, &params, sizeof(params));
		Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
		frame.set(FrameId::Final, { .texture = mView, .sampler = mNearest, .framebuffer = mViewFbo });
		rhi->setPresentBlitSource(mView, mNearest);
	}
	// Cleared for the next frame, a region at a time, its head written again: what the passes after this one add (the
	// panels) goes into it.
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::AllGraphics, PipelineStage::Compute, AccessMask::ShaderRead | AccessMask::ShaderWrite,
		AccessMask::ShaderWrite });
	const auto clearSet = mClearSets[slot];
	rhi->updateDescriptorSets({ { .set = clearSet, .binding = 0, .buffers{ { .buffer = mCost } } } });
	rhi->cmdBindPipeline(cmd, mClearPipeline);
	const DescriptorSetHandle clearSets[] = { clearSet };
	rhi->cmdBindDescriptorSets(cmd, mClearPipeline, 0, clearSets, 1);
	for (const auto& region : mRegions) {
		SfePixelCostClear clear{};
		clear.offset = static_cast<uint32_t>(region.offset / sizeof(uint32_t));
		clear.width = region.width;
		clear.height = region.height;
		clear.count = static_cast<uint32_t>(region.size / sizeof(uint32_t));
		rhi->cmdPushConstants(cmd, mClearPipeline, ShaderStage::Compute, &clear, sizeof(clear));
		rhi->cmdDispatch(cmd, (clear.count + kGroup * kWordsAThread - 1) / (kGroup * kWordsAThread), 1, 1);
	}
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::AllGraphics, AccessMask::ShaderWrite,
		AccessMask::ShaderRead | AccessMask::ShaderWrite });
	mCleared = true;
}
