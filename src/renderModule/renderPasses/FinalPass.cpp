#include "FinalPass.h"

#include <algorithm>
#include <cstdio>

#include "renderModule/MaterialTextures.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "assetsModule/modelModule/Vertex.h"
#include "core/Clocks.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/DebugPanels.h"
#include "debugModule/ProcessMemory.h"
#include "renderModule/PerFrame.h"
#include "renderModule/RenderResources.h"
#include "rhi/GraphicsBackend.h"
#include "systemsModule/Fields.h"
#include "renderModule/DebugView.h"
#include "renderModule/TextRenderer.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "renderModule/renderPasses/SkyCoverPass.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "debugModule/Profiler.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// The frames a glare source was last seen in, which bloom_extract.cs writes (a frame's at its number's place modulo 3),
	// and the number of this one it is told (SfePostBlock::extra.w), both counted modulo kGlareFrames so a float holds it
	// exactly: the glare's star is gathered only in the frames just after one with a source, as most have none.
	constexpr uint32_t kGlareFrames = 1u << 20;
	constexpr uint32_t kGlareSlots = 3;
	// bloom_extract.cs's work group: a tile of this many texels a side.
	constexpr uint32_t kBloomTile = 16;
	uint32_t gFrame = 0;

	// The wide glow's levels, each half the one before, from this many rows whatever the picture's size: it reaches the
	// same share of the picture at any.
	constexpr size_t kGlowLevels = 4;
	constexpr int kGlowRows = 135;
	float& kGlow = SFE::Params::value("Graphics", "glow", 0.f, { .help = "How strong the wide glow round what is brighter than "
		"white is (glow_extract.fs): a lamp, eyes that shine, the sun. 0 none, and it costs nothing.", .min = 0.f, .max = 2.f });
	float& kGlowSpread = SFE::Params::value("Graphics", "glow spread", 0.6f, { .help = "How much of the wide glow lies far from "
		"what glows: 0 close round it, 1 out to a tenth of the picture.", .min = 0.f, .max = 1.f });
	float& kGlowFrom = SFE::Params::value("Graphics", "glow from", 3.f, { .help = "What glows wide: from how many times brighter "
		"than white. At 1 a bright sky glows too, and hazes what stands before it.", .min = 1.f, .max = 20.f });
}

SFE::Render::Held<SFE::Render::PipelineHandle> FinalPass::makeFullscreen(SFE::Render::RenderHardwareInterface* rhi, RenderPassHandle renderPass, const char* vsPath, const char* fsPath) {
	auto pipelineDesc = Utils::screenPipeline(mShaders, renderPass, { mLayout }, fsPath, vsPath);
	// What the application's grade (sfe_user_grade.glsl, in post.fs and post_tonemap.fs) reads of its own is in the user
	// frame set, set 3.
	UserFrameSet::instance().extend(pipelineDesc);
	return own(rhi->createGraphicsPipeline(pipelineDesc));
}

FinalPass::Target FinalPass::makeTarget(const char* name, const uint32_t width, const uint32_t height) {
	auto* rhi = Engine::instance()->rhi();
	TextureDesc desc;
	desc.width = width;
	desc.height = height;
	desc.format = TextureFormat::RGBA16F;
	desc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
	desc.debugName = name;
	desc.always = "drawn into every frame";
	Target t;
	t.width = width;
	t.height = height;
	t.texture = own(rhi->createTexture(desc));
	FramebufferDesc fb;
	fb.width = width;
	fb.height = height;
	fb.renderPass = mBloomPass;
	fb.colorAttachments = { { t.texture } };
	t.fbo = own(rhi->createFramebuffer(fb));
	return t;
}

void FinalPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	SamplerDesc samplerDesc;
	samplerDesc.minFilter = FilterMode::Linear;
	samplerDesc.magFilter = FilterMode::Linear;
	mSampler = own(rhi->createSampler(samplerDesc));

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(2, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(3, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	// bloom_extract.cs's: the picture, the depth, its target, the post block and the glare's frames (mGlareSeen).
	DescriptorSetLayoutDesc bloomLayout;
	bloomLayout.bindings.emplace_back(0, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	bloomLayout.bindings.emplace_back(1, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	bloomLayout.bindings.emplace_back(4, DescriptorType::StorageImage, ShaderStage::Compute);
	bloomLayout.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
	bloomLayout.bindings.emplace_back(16, DescriptorType::StorageBuffer, ShaderStage::Compute);
	mBloomLayout = own(rhi->createDescriptorSetLayout(bloomLayout));
	if (!mGlareSeen) {
		BufferDesc glare;
		glare.size = kGlareSlots * sizeof(uint32_t);
		glare.usage = BufferUsage::Storage;
		glare.cpuAccess = CpuAccess::None;
		glare.debugName = "Glare seen";
		mGlareSeen = own(rhi->createBuffer(glare));
	}
	// One set per frame slot: what it binds alternates with the slot, and writing a set the previous
	// frame still binds costs a copy of it.
	mBloomSets = frameSets(mBloomLayout);
	mPostSets = frameSets(mLayout);
	mToneSets = frameSets(mLayout);

	RenderPassDesc bloomRp;
	bloomRp.colorAttachmentCount = 1;
	bloomRp.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	bloomRp.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	bloomRp.colorAttachments[0].format = TextureFormat::RGBA16F;
	mBloomPass = own(rhi->createRenderPass(bloomRp));

	RenderPassDesc displayRp;
	displayRp.colorAttachmentCount = 1;
	displayRp.colorAttachments[0].loadOp = AttachmentLoadOp::Clear;
	displayRp.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	displayRp.colorAttachments[0].format = TextureFormat::RGBA8;
	mDisplayPass = own(rhi->createRenderPass(displayRp));

	if (const auto shader = keep(mShaders, rhi->loadShader(ShaderStage::Compute, "shaders/bloom_extract.cs"))) {
		ComputePipelineDesc bloom;
		bloom.compute = shader;
		bloom.descriptorSetLayouts = { mBloomLayout };
		mBloomPipeline = own(rhi->createComputePipeline(bloom));
	}
	mPostPipeline = makeFullscreen(rhi, mDisplayPass, "shaders/fullscreen.vs", "shaders/post.fs");
	mTonePipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/post_tonemap.fs");
	mLuminanceLogPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/luminance_log.fs");
	mLuminanceDownPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/luminance_down.fs");
	mAdaptPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/luminance_adapt.fs");
	mGlowExtractPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/glow_extract.fs");
	mGlowDownPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/glow_down.fs");
	mGlowUpPipeline = makeFullscreen(rhi, mBloomPass, "shaders/fullscreen.vs", "shaders/glow_up.fs");
	for (const uint32_t size : { 64u, 16u, 4u, 1u }) {
		mLuminance.push_back(makeTarget("Exposure luminance", size, size));
	}
	mAdapted[0] = makeTarget("Exposure luminance", 1, 1);
	mAdapted[1] = makeTarget("Exposure luminance", 1, 1);
	for (auto& sets : mAdaptSets.make()) {
		for (size_t i = 0; i < mLuminance.size() + 1; ++i) {
			sets.push_back(own(rhi->allocateDescriptorSet(mLayout)));
		}
	}
	for (auto& sets : mGlowSets.make()) {
		for (size_t i = 0; i < 2 * kGlowLevels - 1; ++i) {
			sets.push_back(own(rhi->allocateDescriptorSet(mLayout)));
		}
	}

	resize(renderDataHandle);

	TextRenderer::instance()->bindRenderPass(mDisplayPass);
	mOverlayFont = FontsRegistry::instance()->getFont(SFE::Fonts::kBuiltIn, 22);

	GraphicsPipelineDesc shapeDesc;
	shapeDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/overlay_shape.vs"));
	shapeDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/overlay_shape.fs"));
	shapeDesc.layout.bindings.push_back({ 0, static_cast<uint32_t>(sizeof(Math::Vec2)), VertexInputRate::PerVertex });
	shapeDesc.layout.attributes.push_back({ 0, 0, VertexFormat::Float2, 0, false });
	shapeDesc.topology = PrimitiveTopology::Triangles;
	shapeDesc.cullMode = CullMode::None;
	shapeDesc.depthStencilState.depthTest = false;
	shapeDesc.depthStencilState.depthWrite = false;
	shapeDesc.blend.enabled = true;
	shapeDesc.blend.srcColor = BlendFactor::SrcAlpha;
	shapeDesc.blend.dstColor = BlendFactor::OneMinusSrcAlpha;
	shapeDesc.renderPass = mDisplayPass;
	shapeDesc.pushConstantSize = static_cast<uint32_t>(sizeof(Math::Vec4));
	shapeDesc.pushConstantStages = ShaderStage::Fragment;
	mOverlayFillPipeline = own(rhi->createGraphicsPipeline(shapeDesc));
	shapeDesc.topology = PrimitiveTopology::Lines;
	mOverlayLinePipeline = own(rhi->createGraphicsPipeline(shapeDesc));
}

void FinalPass::resize(SystemsModule::RenderData&) {
	// After the temporal resolve: at the resolved picture's size (ViewportData::postW, postH). What glows a quarter of it
	// each way, written by bloom_extract.cs.
	auto* rhi = Engine::instance()->rhi();
	if (mBloomTex) {
		mBloomTex.reset();
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	TextureDesc bloom;
	bloom.width = static_cast<uint32_t>((std::max)(1, screen.postW / 4));
	bloom.height = static_cast<uint32_t>((std::max)(1, screen.postH / 4));
	bloom.format = TextureFormat::RGBA16F;
	bloom.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled | TextureUsage::Storage;
	bloom.debugName = "Bloom";
	bloom.always = "drawn into every frame";
	mBloomTex = own(rhi->createTexture(bloom));
	mGlowDown.clear();
	mGlowUp.clear();
	const float aspect = static_cast<float>((std::max)(1, screen.postW)) / static_cast<float>((std::max)(1, screen.postH));
	for (size_t i = 0; i < kGlowLevels; ++i) {
		const auto rows = static_cast<uint32_t>((kGlowRows >> i) + 1) & ~1u;
		const auto columns = (std::max)(1u, static_cast<uint32_t>(static_cast<float>(rows) * aspect + 0.5f));
		mGlowDown.push_back(makeTarget("Glow", columns, rows));
		if (i + 1 < kGlowLevels) {
			mGlowUp.push_back(makeTarget("Glow", columns, rows));
		}
	}
	Utils::screenTarget("Display picture", mDisplayTex, mDisplayFbo, mDisplayPass, TextureFormat::RGBA8, 1, true);
	// What the screen shows until the next frame is drawn.
	Engine::instance()->rhi()->setPresentBlitSource(mDisplayTex, mSampler);
}


namespace {
	// The overlay panel, in pixels from the top left.
	constexpr float kPanelX = 12.f;
	constexpr float kPanelY = 12.f;
	constexpr float kPanelWidth = 700.f;
	constexpr float kTextHeight = 156.f;
	constexpr float kGraphHeight = 44.f;
	constexpr float kGraphGap = 6.f;
	constexpr float kPanelHeight = kTextHeight + 2.f * kGraphHeight + kGraphGap + 8.f;

	const SFE::Math::Vec4 kPanelColor{ 0.f, 0.f, 0.f, 0.45f };
	const SFE::Math::Vec4 kFrameColor{ 1.f, 0.92f, 0.2f, 1.f };
	const SFE::Math::Vec4 kGpuColor{ 0.45f, 0.9f, 0.55f, 1.f };
}

void FinalPass::addRect(const Rect& rect, std::vector<Math::Vec2>& out) const {
	const auto toClip = [this](float x, float y) {
		return Math::Vec2{ x / mScreenWidth * 2.f - 1.f, 1.f - y / mScreenHeight * 2.f };
	};
	const auto topLeft = toClip(rect.x, rect.y);
	const auto bottomRight = toClip(rect.x + rect.width, rect.y + rect.height);
	out.push_back(topLeft);
	out.push_back({ bottomRight.x, topLeft.y });
	out.push_back(bottomRight);
	out.push_back(topLeft);
	out.push_back(bottomRight);
	out.push_back({ topLeft.x, bottomRight.y });
}

void FinalPass::addGraph(const Rect& rect, const float* samples, const int count, const int cursor, const float scale,
	std::vector<Math::Vec2>& out) const {
	if (count < 2 || scale <= 0.f) {
		return;
	}
	const auto point = [&](int i) {
		// The cursor holds the oldest sample, so time runs left to right from there.
		const float value = samples[(cursor + i) % count];
		const float x = rect.x + rect.width * static_cast<float>(i) / static_cast<float>(count - 1);
		const float y = rect.y + rect.height * (1.f - (std::min)(value, scale) / scale);
		return Math::Vec2{ x / mScreenWidth * 2.f - 1.f, 1.f - y / mScreenHeight * 2.f };
	};
	auto previous = point(0);
	for (int i = 1; i < count; ++i) {
		const auto current = point(i);
		out.push_back(previous);
		out.push_back(current);
		previous = current;
	}
}

void FinalPass::drawShapes(const Render::CommandListHandle cmd, const PipelineHandle pipeline,
	const std::vector<Math::Vec2>& vertices, const Math::Vec4& color) {
	if (vertices.empty() || !pipeline) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	const auto allocation = rhi->allocTransient(vertices.size() * sizeof(Math::Vec2));
	if (!allocation) {
		return;
	}
	std::memcpy(allocation.data, vertices.data(), vertices.size() * sizeof(Math::Vec2));
	rhi->cmdBindPipeline(cmd, pipeline);
	rhi->cmdBindVertexBuffer(cmd, 0, allocation.buffer, allocation.offset);
	rhi->cmdPushConstants(cmd, pipeline, ShaderStage::Fragment, &color, sizeof(color));
	rhi->cmdDraw(cmd, static_cast<uint32_t>(vertices.size()));
}

// Which backend and GPU the frame ran on, what it cost, and the same over the last few seconds.
void FinalPass::drawOverlay(const Render::CommandListHandle cmd, const int screenWidth, const int screenHeight) {
	auto* rhi = Engine::instance()->rhi();
	const auto* info = SystemsModule::RenderDebugInfo::instance();
	mScreenWidth = static_cast<float>(screenWidth);
	mScreenHeight = static_cast<float>(screenHeight);
	if (mScreenWidth <= 0.f || mScreenHeight <= 0.f) {
		return;
	}

	float worst = 0.f;
	float sum = 0.f;
	int samples = 0;
	for (const auto ms : info->frameMsHistory) {
		if (ms <= 0.f) {
			continue; // the ring has not filled yet
		}
		worst = (std::max)(worst, ms);
		sum += ms;
		++samples;
	}
	const float average = samples ? sum / static_cast<float>(samples) : 0.f;
	// One stall would flatten every other frame against the bottom, so the scale follows the average and lets
	// a spike past four times it run off the top; the text still says how bad the worst frame was.
	const float scale = (std::max)(8.f, (std::min)(worst, average * 4.f)) * 1.2f;

	// Below the debug UI's bar, which counts in the window's pixels: the picture here is drawn up or down to the window.
	const auto& window = Engine::instance()->getWindow()->getScreenData();
	const float toWindowY = window.height > 0 ? static_cast<float>(window.height) / mScreenHeight : 1.f;
	const float panelY = kPanelY + DebugPanels::topInset() / toWindowY;
	const Rect frameGraph{ kPanelX + 8.f, panelY + kTextHeight, kPanelWidth - 16.f, kGraphHeight };
	const Rect gpuGraph{ frameGraph.x, frameGraph.y + kGraphHeight + kGraphGap, frameGraph.width, kGraphHeight };
	const Rect panel{ kPanelX, panelY, kPanelWidth, kPanelHeight };

	mOverlayVertices.clear();
	addRect(panel, mOverlayVertices);
	drawShapes(cmd, mOverlayFillPipeline, mOverlayVertices, kPanelColor);

	mOverlayVertices.clear();
	addGraph(frameGraph, info->frameMsHistory, SystemsModule::RenderDebugInfo::kHistory, info->historyCursor, scale, mOverlayVertices);
	drawShapes(cmd, mOverlayLinePipeline, mOverlayVertices, kFrameColor);

	mOverlayVertices.clear();
	addGraph(gpuGraph, info->gpuMsHistory, SystemsModule::RenderDebugInfo::kHistory, info->historyCursor, scale, mOverlayVertices);
	drawShapes(cmd, mOverlayLinePipeline, mOverlayVertices, kGpuColor);

	constexpr double kMegabyte = 1024.0 * 1024.0;
	const auto gpuMemory = rhi->gpuMemory();
	const auto processMemory = Debug::processMemory();
	// Where the camera is and which way it looks, in the form --camera and --camera-rot take (gather's).
	const auto cameraPos = mCameraPos;
	const auto cameraRot = mCameraRot;
	// The GPU's work and the main thread's own (its waits left out), each with its share of the frame.
	const auto load = SFE::Debug::Profiler::load();
	// Never a GPU that took no time where the device cannot time.
	char gpuText[48];
	if (rhi->timesGpu()) {
		std::snprintf(gpuText, sizeof(gpuText), "gpu %.1f ms %.0f%%", static_cast<double>(load.gpuMs), static_cast<double>(load.gpu) * 100.0);
	}
	else {
		std::snprintf(gpuText, sizeof(gpuText), "gpu not timed");
	}
	char overlay[512];
	std::snprintf(
		overlay,
		sizeof(overlay),
		"%s | %s\nframe %.1f ms (%.0f fps)  worst %.1f\n%s  cpu %.1f ms %.0f%%\nram %.0f MB (committed %.0f)\nvram %.0f MB: targets %.0f  depth %.0f  textures %.0f  meshes %.0f  buffers %.0f\ncamera %.1f,%.1f,%.1f  rot %.1f,%.1f,%.1f",
		graphicsBackendName(activeGraphicsBackend()),
		rhi->deviceName(),
		static_cast<double>(average),
		average > 0.f ? 1000.0 / static_cast<double>(average) : 0.0,
		static_cast<double>(worst),
		gpuText,
		static_cast<double>(load.cpuMs),
		static_cast<double>(load.cpu) * 100.0,
		static_cast<double>(processMemory.inRam) / kMegabyte,
		static_cast<double>(processMemory.committed) / kMegabyte,
		static_cast<double>(gpuMemory.total()) / kMegabyte,
		static_cast<double>(gpuMemory.targets) / kMegabyte,
		static_cast<double>(gpuMemory.depth) / kMegabyte,
		static_cast<double>(gpuMemory.textures) / kMegabyte,
		static_cast<double>(gpuMemory.meshes) / kMegabyte,
		static_cast<double>(gpuMemory.buffers) / kMegabyte,
		static_cast<double>(cameraPos.x), static_cast<double>(cameraPos.y), static_cast<double>(cameraPos.z),
		static_cast<double>(cameraRot.x), static_cast<double>(cameraRot.y), static_cast<double>(cameraRot.z)
	);
	TextRenderer::instance()->renderText(cmd, overlay, kPanelX + 8.f, panelY + 22.f, 1.f, Math::Vec3{ 1.f, 0.92f, 0.2f }, mOverlayFont);
}

void FinalPass::fill(const Render::CommandListHandle cmd, const PipelineHandle pipeline, const DescriptorSetHandle set, const Target& target,
	std::vector<WriteDescriptor> writes, const TransientAllocation& post) {
	auto* rhi = Engine::instance()->rhi();
	writes.push_back({ .set = set, .binding = 15, .buffers{ { post.buffer, 0, sizeof(SfePostBlock) } } });
	rhi->updateDescriptorSets(writes);
	RenderPassBeginInfo begin;
	begin.renderPass = mBloomPass;
	begin.framebuffer = target.fbo;
	begin.width = target.width;
	begin.height = target.height;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, pipeline);
	rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1, &post.offset, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}

void FinalPass::glow(const Render::CommandListHandle cmd, const TextureHandle src, const TransientAllocation& post) {
	const auto& sets = mGlowSets.now();
	size_t step = 0;
	const auto run = [&](const PipelineHandle pipeline, const Target& target, const TextureHandle first, const uint32_t binding, const TextureHandle second) {
		const DescriptorSetHandle set = sets[step++];
		std::vector<WriteDescriptor> writes{ { .set = set, .binding = 0, .images{ { first, mSampler } } } };
		if (second) {
			writes.push_back({ .set = set, .binding = binding, .images{ { second, mSampler } } });
		}
		fill(cmd, pipeline, set, target, std::move(writes), post);
	};
	run(mGlowExtractPipeline, mGlowDown[0], src, 2, mAdapted[mAdaptedCurrent].texture);
	for (size_t i = 1; i < kGlowLevels; ++i) {
		run(mGlowDownPipeline, mGlowDown[i], mGlowDown[i - 1].texture, 0, {});
	}
	for (size_t i = kGlowLevels - 1; i-- > 0;) {
		run(mGlowUpPipeline, mGlowUp[i], mGlowDown[i].texture, 1, i + 2 < kGlowLevels ? mGlowUp[i + 1].texture : mGlowDown[i + 1].texture);
	}
}

void FinalPass::adapt(SystemsModule::RenderData& renderDataHandle, const Render::CommandListHandle cmd, const TextureHandle src,
	const TransientAllocation& post) {
	auto& sets = mAdaptSets.now();
	const auto position = renderDataHandle.frame.texture(FrameId::SceneDepth);
	const auto run = [&](const PipelineHandle pipeline, const DescriptorSetHandle set, const Target& target, std::vector<WriteDescriptor> writes) {
		fill(cmd, pipeline, set, target, std::move(writes), post);
	};

	const auto metered = renderDataHandle.frame.texture(kMetered);
	run(mLuminanceLogPipeline, sets[0], mLuminance[0], { { .set = sets[0], .binding = 0, .images{ { metered ? metered : src, mSampler } } } });
	for (size_t i = 1; i < mLuminance.size(); ++i) {
		run(mLuminanceDownPipeline, sets[i], mLuminance[i], { { .set = sets[i], .binding = 0, .images{ { mLuminance[i - 1].texture, mSampler } } } });
	}
	const uint32_t next = 1 - mAdaptedCurrent;
	const auto& previous = mAdaptedValid ? mAdapted[mAdaptedCurrent].texture : mLuminance.back().texture;
	const auto adaptSet = sets[mLuminance.size()];
	// What the eye leaves of the exposure for the sky kept out of where it stands (SkyCoverPass), white (all of it) while
	// nothing keeps any out.
	auto eyeCover = renderDataHandle.frame.texture(SkyCoverPass::kEye);
	if (!eyeCover) {
		if (const auto* white = SFE::Render::whiteTexel()) {
			eyeCover = white->texture;
		}
	}
	run(mAdaptPipeline, adaptSet, mAdapted[next], {
		{ .set = adaptSet, .binding = 0, .images{ { mLuminance.back().texture, mSampler } } },
		{ .set = adaptSet, .binding = 1, .images{ { previous, mSampler } } },
		{ .set = adaptSet, .binding = 2, .images{ { position ? position : src, mSampler } } },
		{ .set = adaptSet, .binding = 3, .images{ { eyeCover, mSampler } } },
	});
	mAdaptedCurrent = next;
	mAdaptedValid = true;
	renderDataHandle.frame.set(kEye, { .texture = mAdapted[next].texture, .sampler = mSampler });
}

void FinalPass::gather(SystemsModule::RenderData& renderDataHandle) {
	if (auto* cameras = ECSHandler::getSystem<SystemsModule::CameraSystem>()) {
		if (const auto transform = ECSHandler::registry().pinComponent<const TransformComponent>(cameras->getCurrentCamera())) {
			mCameraPos = transform->getPos(true);
			mCameraRot = transform->getRotate();
		}
	}
}

void FinalPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	const auto src = renderDataHandle.frame.texture(FrameId::Final);
		if (!src || !mPostPipeline) {
			return;
		}

	auto* rhi = Engine::instance()->rhi();
	const auto mBloomSet = mBloomSets.now();
	const auto mPostSet = mPostSets.now();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	auto& gfx = renderDataHandle.graphics;

	mPostParams.bloomStrength = gfx.bloom ? gfx.bloomStrength : 0.f;
	mPostParams.exposure = gfx.exposure * renderDataHandle.exposure;
	mPostParams.ca = gfx.chromaticAberration;
	mPostParams.sharpness = gfx.sharpness;
	mPostParams.autoExposure = gfx.autoExposure ? 1.f : 0.f;
	mPostParams.flareStrength = gfx.flareStrength;
	mPostParams.warmth = gfx.warmth;
	mPostParams.saturation = gfx.saturation;
	mPostParams.contrast = gfx.contrast;
	mPostParams.aspect = static_cast<float>((std::max)(1, screen.postW)) / static_cast<float>((std::max)(1, screen.postH));
	const auto& seen = renderDataHandle.seen;
	mPostParams.adaptSpeed = seen.toBright > 0.f ? seen.toBright : gfx.adaptationSpeed;
	mPostParams.seen = Math::Vec4(seen.dazzle, seen.toDark > 0.f ? seen.toDark : gfx.adaptationSpeed, seen.count > 0 ? seen.veil : 0.f,
		1.f / (std::max)(seen.wide * seen.wide, 1e-6f));
	// A still picture is seen by an eye used to it (adaptSeconds below).
	static float& brightPlaces = Params::value("Graphics", "exposure bright", 0.f, { .help = "Auto exposure: the share of the "
		"brightness of the picture's bright places (the root of its luminance's mean square) the eye is used to at the least, "
		"so what is lit in the dark is not burnt out. 0: the mean of the whole picture alone.", .min = 0.f, .max = 2.f });
	mPostParams.pupil = Math::Vec4(SFE::Clocks::stillPicture() ? 1.f : seen.pupil, brightPlaces, 0.f, 0.f);
	static_assert(Render::SeenLights::kMost == kSfeSeenLights);
	for (size_t i = 0; i < Render::SeenLights::kMost; ++i) {
		const auto light = i < seen.count ? seen.lights[i] : Render::SeenLight{};
		mPostParams.seenWay[i] = renderDataHandle.current.view * Math::Vec4(light.way, 0.f);
		mPostParams.seenLight[i] = Math::Vec4(light.light, 0.f);
	}
	const auto& projection = renderDataHandle.current.projection;
	mPostParams.extra.y = 1.f / projection[0][0];
	mPostParams.extra.z = 1.f / projection[1][1];
	// By the frame's step, so the same frames adapt alike. A still picture adapts at once, so the same frame comes out the
	// same whatever ran before it.
	mPostParams.adaptSeconds = !mAdaptedValid || SFE::Clocks::stillPicture() ? 1e6f : (std::min)(Engine::instance()->getDeltaTime(), 1.f);
	// Where the key light is on screen, and how bright, for the flare.
	mPostParams.sunInFront = 0.f;
	mPostParams.sunColor.xyz = Math::Vec3(0.f);
	const auto* key = renderDataHandle.directional.empty() ? nullptr : &renderDataHandle.directional.front();
	const auto up = Fields::up(renderDataHandle.mCameraPos);
	const float keyHeight = key ? Math::dot(key->toLight, up) : 1.f;
	if (key && keyHeight > -0.05f) {
		const Math::Vec3 far = renderDataHandle.mCameraPos + key->toLight * 1000.f;
		const auto clip = renderDataHandle.current.PV * Math::Vec4{ far.x, far.y, far.z, 1.f };
		if (clip.w > 0.f) {
			mPostParams.sunU = clip.x / clip.w * 0.5f + 0.5f;
			mPostParams.sunV = clip.y / clip.w * 0.5f + 0.5f;
			mPostParams.sunInFront = 1.f;
		}
		mPostParams.sunColor.xyz = key->radiance;
	}
	// The key light's height over the level at the eye, for the application's grade (sfe_user_grade.glsl).
	mPostParams.keyHeight = keyHeight;
	mPostParams.extra.x = gfx.sunRays;
	mPostParams.glow = Math::Vec4(kGlow, kGlowSpread, kGlowFrom, 0.f);
	// A debug term carries a value to be read off the image, not a picture to be graded. Exposure
	// silently rescales it, which turns any absolute reading into nonsense.
	if (Render::debugView() != 0) {
		mPostParams.bloomStrength = 0.f;
		mPostParams.glow.x = 0.f;
		mPostParams.seen.z = 0.f;
		mPostParams.exposure = 1.f;
		mPostParams.ca = 0.f;
	}
	gFrame = SFE::Clocks::restarting() ? 0 : (gFrame + 1) % kGlareFrames;
	mPostParams.extra.w = static_cast<float>(gFrame);
	const auto post = rhi->allocTransient(mPostParams);
	adapt(renderDataHandle, cmd, src, post);

	const bool glows = mPostParams.glow.x != 0.f;
	if (glows) {
		glow(cmd, src, post);
	}
	const TextureHandle glowing = glows ? mGlowUp.front().texture : mBloomTex;

	if (gfx.bloom && mBloomPipeline) {
		WriteDescriptor w{};
		w.set = mBloomSet;
		w.binding = 0;
		w.images.push_back({ src, mSampler });
		// The layout's dynamic binding 15 must hold a buffer, and Vulkan wants its offset at the bind.
		WriteDescriptor params{};
		params.set = mBloomSet;
		params.binding = 15;
		params.buffers.push_back({ post.buffer, 0, sizeof(SfePostBlock) });
		WriteDescriptor glare{};
		glare.set = mBloomSet;
		glare.binding = 16;
		glare.buffers.push_back({ mGlareSeen, 0, kGlareSlots * sizeof(uint32_t) });
		// The scene's depth, for the sun's rays to be gathered from the sky alone (bloom_extract.cs); without it all of it
		// is taken for the sky, as it was before.
		WriteDescriptor depth{};
		depth.set = mBloomSet;
		depth.binding = 1;
		if (const auto scene = renderDataHandle.frame.texture(FrameId::SceneDepth)) {
			depth.images.push_back({ scene, renderDataHandle.frame.sampler(FrameId::SceneDepth) });
		}
		else if (const auto* white = SFE::Render::whiteTexel()) {
			depth.images.push_back({ white->texture, mSampler });
		}
		else {
			depth.images.push_back({ src, mSampler });
		}
		WriteDescriptor target{};
		target.set = mBloomSet;
		target.binding = 4;
		target.images.push_back({ .texture = mBloomTex });
		rhi->updateDescriptorSets({ w, params, glare, depth, target });

		const auto width = static_cast<uint32_t>((std::max)(1, screen.postW / 4));
		const auto height = static_cast<uint32_t>((std::max)(1, screen.postH / 4));
		rhi->cmdBindPipeline(cmd, mBloomPipeline);
		rhi->cmdBindDescriptorSets(cmd, mBloomPipeline, 0, mBloomSet.address(), 1, &post.offset, 1);
		rhi->cmdDispatch(cmd, (width + kBloomTile - 1) / kBloomTile, (height + kBloomTile - 1) / kBloomTile, 1);
	}

	// Every pixel through the tonemap once, for the sharpening to compare its neighbours: into the scene's other picture,
	// half floats, as 8 bits would round what is compared.
	const auto toned = mTonePipeline ? renderDataHandle.resources->nextPicture(src, mBloomPass, true) : Resources::Picture{};
	if (toned.framebuffer) {
		const auto toneSet = mToneSets.now();
		rhi->updateDescriptorSets({
			{ .set = toneSet, .binding = 0, .images{ { src, mSampler } } },
			{ .set = toneSet, .binding = 1, .images{ { mBloomTex, mSampler } } },
			{ .set = toneSet, .binding = 2, .images{ { mAdapted[mAdaptedCurrent].texture, mSampler } } },
			{ .set = toneSet, .binding = 4, .images{ { glowing, mSampler } } },
			{ .set = toneSet, .binding = 15, .buffers{ { post.buffer, 0, sizeof(SfePostBlock) } } },
		});
		RenderPassBeginInfo beginInfo;
		beginInfo.framebuffer = toned.framebuffer;
		beginInfo.renderPass = mBloomPass;
		beginInfo.width = screen.postW;
		beginInfo.height = screen.postH;
		rhi->cmdBeginRenderPass(cmd, beginInfo);
		rhi->cmdBindPipeline(cmd, mTonePipeline);
		rhi->cmdBindDescriptorSets(cmd, mTonePipeline, 0, toneSet.address(), 1, &post.offset, 1);
		UserFrameSet::instance().bind(cmd, mTonePipeline);
		Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
	}

	{
		std::vector<WriteDescriptor> writes;
		{
			WriteDescriptor w{};
			w.set = mPostSet;
			w.binding = 0;
			w.images.push_back({ src, mSampler });
			writes.push_back(std::move(w));
		}
		{
			WriteDescriptor w{};
			w.set = mPostSet;
			w.binding = 3;
			w.images.push_back({ toned.texture ? toned.texture : src, mSampler });
			writes.push_back(std::move(w));
		}
		{
			WriteDescriptor w{};
			w.set = mPostSet;
			w.binding = 1;
			w.images.push_back({ mBloomTex, mSampler });
			writes.push_back(std::move(w));
		}
		{
			WriteDescriptor w{};
			w.set = mPostSet;
			w.binding = 2;
			w.images.push_back({ mAdapted[mAdaptedCurrent].texture, mSampler });
			writes.push_back(std::move(w));
		}
		writes.push_back({ .set = mPostSet, .binding = 4, .images{ { glowing, mSampler } } });
		{
			WriteDescriptor w{};
			w.set = mPostSet;
			w.binding = 15;
			w.buffers.push_back({ post.buffer, 0, sizeof(SfePostBlock) });
			writes.push_back(std::move(w));
		}
		rhi->updateDescriptorSets(writes);

		RenderPassBeginInfo beginInfo;
		beginInfo.framebuffer = mDisplayFbo;
		beginInfo.renderPass = mDisplayPass;
		beginInfo.width = screen.postW;
		beginInfo.height = screen.postH;
		rhi->cmdBeginRenderPass(cmd, beginInfo);
		rhi->cmdBindPipeline(cmd, mPostPipeline);
		rhi->cmdBindDescriptorSets(cmd, mPostPipeline, 0, mPostSet.address(), 1, &post.offset, 1);
		UserFrameSet::instance().bind(cmd, mPostPipeline);
		Utils::renderQuad(cmd);
		// Unless the player turned the frame's timings off (Window::display). Where they show is kept clear of the debug UI's
		// windows while they are on, the debug UI up or not, so the windows that open with it find them there (counted from
		// under its bar, in the window's pixels: DebugPanels::keepClear).
		const auto* display = Engine::instance()->getWindow()->display();
		const bool timings = mOverlayFont && (!display || display->frameInfo);
		const float toWindowX = screen.postW > 0 ? static_cast<float>(screen.width) / static_cast<float>(screen.postW) : 1.f;
		const float toWindowY = screen.postH > 0 ? static_cast<float>(screen.height) / static_cast<float>(screen.postH) : 1.f;
		SFE::DebugPanels::keepClear("frame timings", timings
			? SFE::DebugPanels::Box{ kPanelX * toWindowX, kPanelY * toWindowY, kPanelWidth * toWindowX, kPanelHeight * toWindowY }
			: SFE::DebugPanels::Box{});
		if (timings && !SFE::Clocks::stillPicture() && SFE::DebugPanels::shown()) {
			drawOverlay(cmd, screen.postW, screen.postH);
		}
		rhi->cmdEndRenderPass(cmd);
	}

	renderDataHandle.frame.set(FrameId::Final, { .texture = mDisplayTex, .sampler = mSampler, .framebuffer = mDisplayFbo });
	rhi->setPresentBlitSource(mDisplayTex, mSampler);
}
