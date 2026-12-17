#include "ParticlePass.h"

#include <algorithm>
#include <array>
#include <cstring>

#include "renderModule/MaterialTextures.h"
#include "assetsModule/modelModule/Vertex.h"
#include "core/Clocks.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/SceneLights.h"
#include "renderModule/FrameBlackboard.h"
#include "renderModule/GBuffer.h"
#include "renderModule/Particles.h"
#include "renderModule/RenderResources.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
	// What the lit particles read of the light: SfeSpriteBlock, SfeLiquidBlock; the particles' own (SfeField) are
	// Particles.h's, the lights' (SfePointLight) SceneLights.h's.
	using Particles::SfeField;
	using Particles::kSfeFields;
#include "../../../bin/shaders/sfe_particle_light.glsl"
}

namespace {
	using SFE::Render::Particles::SfeCatcher;
	using SFE::Render::Particles::SfeParticle;
	using SFE::Render::Particles::kCatchers;
	using SFE::Render::Particles::kMaxCaught;
	using SFE::Render::Particles::kShapeWords;
	using SFE::Render::Particles::kCapacity;
	using SFE::Render::Particles::kMaxSpawn;

	// The drops caught in a frame slot (particles.cs's SfeCaught): its head, then two vec4 each.
	constexpr size_t kCaughtHead = sizeof(SFE::Render::Particles::SfeCaughtHead);
	constexpr size_t kCaughtSize = kCaughtHead + kMaxCaught * 8 * sizeof(float);

	// Metres a second of a wind of strength 1 (SharedMatrices.wind), what drifting particles are carried at.
	constexpr float kWindSpeed = 3.f;
	// One particle step's work group (particles.cs local_size_x).
	constexpr uint32_t kGroup = 64;

	// A particle's corners, two triangles round the middle.
	SFE::Render::BufferHandle makeQuad() {
		const std::array<SFE::Vertex2D, 6> quad{ {
			{ { -1.f, -1.f }, { 0.f, 0.f } }, { { 1.f, -1.f }, { 1.f, 0.f } }, { { 1.f, 1.f }, { 1.f, 1.f } },
			{ { -1.f, -1.f }, { 0.f, 0.f } }, { { 1.f, 1.f }, { 1.f, 1.f } }, { { -1.f, 1.f }, { 0.f, 1.f } },
		} };
		SFE::Render::BufferDesc desc;
		desc.usage = SFE::Render::BufferUsage::Vertex;
		desc.size = sizeof(quad);
		desc.cpuAccess = SFE::Render::CpuAccess::None;
		desc.debugName = "Particle quad";
		return SFE::Engine::instance()->rhi()->createBuffer(desc, quad.data());
	}

	// The pipeline drawing particles from makeQuad's corners, one instance a particle.
	SFE::Render::GraphicsPipelineDesc quadPipeline() {
		SFE::Render::GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(SFE::Vertex2D)), SFE::Render::VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, SFE::Render::VertexFormat::Float2, static_cast<uint32_t>(offsetof(SFE::Vertex2D, position)), false);
		desc.topology = SFE::Render::PrimitiveTopology::Triangles;
		desc.cullMode = SFE::Render::CullMode::None;
		desc.depthStencilState.depthTest = true;
		return desc;
	}
}

void ParticlePass::init(SystemsModule::RenderData&) {
	auto* rhi = Engine::instance()->rhi();
	const auto slots = (std::max)(1u, rhi->framesInFlight());

	DescriptorSetLayoutDesc stepLayout;
	stepLayout.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(2, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(3, DescriptorType::StorageBuffer, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(4, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(6, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(7, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(8, DescriptorType::StorageBuffer, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(9, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	stepLayout.bindings.emplace_back(10, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
	mStepLayout = own(rhi->createDescriptorSetLayout(stepLayout));

	DescriptorSetLayoutDesc chipLayout;
	chipLayout.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	chipLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex);
	mChipLayout = own(rhi->createDescriptorSetLayout(chipLayout));

	for (uint32_t i = 0; i < slots; ++i) {
		mStepSets.push_back(own(rhi->allocateDescriptorSet(mStepLayout)));
		mChipSets.push_back(own(rhi->allocateDescriptorSet(mChipLayout)));
		BufferDesc caught;
		caught.size = kCaughtSize;
		caught.usage = BufferUsage::Storage;
		caught.cpuAccess = CpuAccess::Read;
		caught.debugName = "particles caught";
		mCaught.push_back(own(rhi->createBuffer(caught)));
		mCaughtRead.push_back(0);
	}
	BufferDesc shapes;
	shapes.size = sizeof(uint32_t) * kShapeWords * kCatchers;
	shapes.usage = BufferUsage::Storage;
	shapes.cpuAccess = CpuAccess::None;
	shapes.debugName = "particle catchers' shapes";
	mShapes = own(rhi->createBuffer(shapes));

	ComputePipelineDesc step;
	step.compute = keep(mShaders, rhi->loadShader(ShaderStage::Compute, "shaders/particles.cs"));
	step.descriptorSetLayouts = { mStepLayout };
	step.pushConstantSize = sizeof(SFE::Render::Particles::SfeParticleStep);
	mStep = own(rhi->createComputePipeline(step));

	mQuad = own(makeQuad());
	mGBufferPass = own(rhi->createRenderPass(gBufferPassDesc(true)));
	auto chips = quadPipeline();
	chips.depthStencilState.depthWrite = true;
	chips.depthStencilState.depthCompareOp = CompareOp::Greater;
	chips.blend.enabled = false;
	chips.renderPass = mGBufferPass;
	chips.descriptorSetLayouts = { mChipLayout };
	chips.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/particle_chip.vs"));
	chips.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/particle_chip.fs"));
	mChips = own(rhi->createGraphicsPipeline(chips));
}

void ParticlePass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	// They only move on screen, so by the animation clock's steps: still while it is held, and nothing let go into the
	// held frames. When the pictures start again (the first frame of a hold) none of what flew before is kept.
	const double now = Engine::instance()->animationClock();
	const float dt = (std::min)(SFE::Clocks::step(), 0.1f);
	auto spawned = Particles::take(now);
	if (SFE::Clocks::held()) {
		spawned.clear();
	}
	auto* rhi = Engine::instance()->rhi();
	if (SFE::Clocks::restarting()) {
		mHead = 0;
		if (mParticles) {
			static const std::vector<SfeParticle> none(kCapacity);
			rhi->updateBuffer(mParticles, 0, sizeof(SfeParticle) * kCapacity, none.data());
		}
	}
	// What the drops and the motes are drawn from, each frame: none until the first frame one lives.
	renderDataHandle.frame.set(FrameId::ParticleBuffer, { .buffer = mParticles });
	const auto slot = rhi->frameInFlight() % mStepSets.size();
	// What this slot's last step caught, done with now that the slot comes round again: told on.
	if (const auto* head = static_cast<const uint32_t*>(rhi->mapBuffer(mCaught[slot], MapMode::Read))) {
		const uint32_t count = head[0];
		const uint32_t fresh = (std::min)(count - mCaughtRead[slot], kMaxCaught);
		if (fresh > 0) {
			const auto* entries = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(head) + kCaughtHead);
			std::vector<Particles::Caught> caught;
			caught.reserve(fresh);
			for (uint32_t k = count - fresh; k != count; ++k) {
				const float* entry = entries + 8 * (k % kMaxCaught);
				caught.push_back({ static_cast<uint32_t>(entry[4]), { entry[0], entry[1], entry[2] }, entry[3], { entry[5], entry[6], entry[7] } });
			}
			Particles::tell(caught);
		}
		mCaughtRead[slot] = count;
		rhi->unmapBuffer(mCaught[slot]);
	}
	auto& frame = renderDataHandle.frame;
	const auto depth = frame.texture(FrameId::GBufferDepth);
	const auto normal = frame.texture(FrameId::GBufferNormal);
	const auto albedo = frame.texture(FrameId::GBufferAlbedo);
	const auto material = frame.texture(FrameId::GBufferMaterial);
	const auto gBuffer = frame.framebuffer(FrameId::GBufferFbo);
	if (!mStep || !mChips || !Particles::alive(now) || !depth || !normal || !albedo || !material || !gBuffer) {
		return;
	}
	if (!mParticles) {
		const std::vector<SfeParticle> none(kCapacity);
		BufferDesc desc;
		desc.size = sizeof(SfeParticle) * kCapacity;
		desc.usage = BufferUsage::Storage;
		desc.cpuAccess = CpuAccess::None;
		desc.debugName = "particles";
		mParticles = own(rhi->createBuffer(desc, none.data()));
		frame.set(FrameId::ParticleBuffer, { .buffer = mParticles });
	}
	const BufferHandle particles = mParticles;
	const auto block = rhi->allocTransient(sizeof(SfeParticle) * kMaxSpawn);
	if (!block) {
		return;
	}
	const auto count = static_cast<uint32_t>(spawned.size());
	std::memcpy(block.data, spawned.data(), sizeof(SfeParticle) * count);
	// The catchers where they are now, a shape given anew put in.
	std::array<SfeCatcher, kCatchers> catchers{};
	std::array<uint64_t, kCatchers> versions{};
	const uint32_t catching = Particles::catchers(catchers, versions);
	for (uint32_t id = 0; id < kCatchers; ++id) {
		if (versions[id] != mShapeVersions[id]) {
			mShapeVersions[id] = versions[id];
			auto filled = Particles::filledOf(id);
			filled.resize(kShapeWords, 0u);
			rhi->updateBuffer(mShapes, sizeof(uint32_t) * kShapeWords * id, sizeof(uint32_t) * kShapeWords, filled.data());
		}
	}
	const auto placed = rhi->allocTransient(sizeof(catchers));
	if (!placed) {
		return;
	}
	std::memcpy(placed.data, catchers.data(), sizeof(catchers));
	SFE::Render::Particles::SfeParticleStep push{};
	push.dt = dt;
	push.start = mHead;
	push.count = count;
	push.windSpeed = kWindSpeed;
	push.catchers = catching;
	mHead = (mHead + count) % kCapacity;

	const DescriptorSetHandle stepSet = mStepSets[slot];
	const DescriptorSetHandle chipSet = mChipSets[slot];
	rhi->updateDescriptorSets({
		{ .set = stepSet, .binding = 1, .buffers{ { particles } } },
		{ .set = stepSet, .binding = 2, .buffers{ { block.buffer, 0, sizeof(SfeParticle) * kMaxSpawn } } },
		{ .set = stepSet, .binding = 3, .buffers{ { mShapes } } },
		{ .set = stepSet, .binding = 4, .buffers{ { placed.buffer, 0, sizeof(catchers) } } },
		{ .set = stepSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = stepSet, .binding = 6, .images{ { depth, frame.sampler(FrameId::GBufferDepth) } } },
		{ .set = stepSet, .binding = 7, .images{ { normal, frame.sampler(FrameId::GBufferNormal) } } },
		{ .set = stepSet, .binding = 9, .images{ { albedo, frame.sampler(FrameId::GBufferAlbedo) } } },
		{ .set = stepSet, .binding = 10, .images{ { material, frame.sampler(FrameId::GBufferMaterial) } } },
		{ .set = stepSet, .binding = 8, .buffers{ { mCaught[slot] } } },
		{ .set = chipSet, .binding = 1, .buffers{ { particles } } },
		{ .set = chipSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
	});

	// What the G-buffer passes drew finished before it is read, and last frame's draws of the particles before they move.
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::AllGraphics, PipelineStage::Compute,
		AccessMask::ColorAttachmentWrite | AccessMask::DepthStencilAttachmentWrite | AccessMask::ShaderRead, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	rhi->cmdBindPipeline(cmd, mStep);
	const uint32_t offsets[] = { block.offset, placed.offset };
	rhi->cmdBindDescriptorSets(cmd, mStep, 0, &stepSet, 1, offsets, 2);
	rhi->cmdPushConstants(cmd, mStep, ShaderStage::Compute, &push, sizeof(push));
	rhi->cmdDispatch(cmd, (kCapacity + kGroup - 1) / kGroup);
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::VertexShader, AccessMask::ShaderWrite, AccessMask::ShaderRead });
	// And what was caught, for its slot's next turn to read.
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Host, AccessMask::ShaderWrite, AccessMask::HostRead });

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = mGBufferPass;
	begin.framebuffer = gBuffer;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mChips);
	rhi->cmdBindVertexBuffer(cmd, 0, mQuad);
	rhi->cmdBindDescriptorSets(cmd, mChips, 0, &chipSet, 1);
	rhi->cmdDraw(cmd, 6, kCapacity);
	rhi->cmdEndRenderPass(cmd);
}

namespace {
	// The side of the square of lattice cells a curled speck's noise reads its corners from (particle_sprite.fs's
	// kSpeckNoiseCells): the cells from -256 to 255 each way, which hold every cell its noise reaches.
	constexpr uint32_t kNoiseCells = 512;

	// sfeCellHash (sfe.glsl) as the value sfeValueNoise makes of it, in [0, 1): the same bits as the shader's.
	float cellHash(const uint32_t x, const uint32_t y) {
		uint32_t h = (x * 1664525u) ^ (y * 1013904223u * 747796405u) ^ 2891336453u;
		h ^= h >> 16u;
		h *= 2246822519u;
		h ^= h >> 13u;
		h *= 3266489917u;
		h ^= h >> 16u;
		return static_cast<float>(h >> 8u) / 16777216.f;
	}
}

void ParticleSpritePass::init(SystemsModule::RenderData&) {
	auto* rhi = Engine::instance()->rhi();
	mRenderPass = own(createFinalDepthRenderPass());

	// The noise's lattice, hashed once here rather than four times for each of the nine noise samples of every pixel.
	// Past the middle a texel holds the cell below 0 that repeating puts there, its number wrapped as the shader's
	// uvec2(ivec2) has it.
	std::vector<float> hashes(static_cast<size_t>(kNoiseCells) * kNoiseCells);
	for (uint32_t y = 0; y < kNoiseCells; ++y) {
		for (uint32_t x = 0; x < kNoiseCells; ++x) {
			hashes[static_cast<size_t>(y) * kNoiseCells + x] =
				cellHash(x < kNoiseCells / 2 ? x : x - kNoiseCells, y < kNoiseCells / 2 ? y : y - kNoiseCells);
		}
	}
	TextureDesc noise;
	noise.width = kNoiseCells;
	noise.height = kNoiseCells;
	noise.format = TextureFormat::R32F;
	noise.debugName = "Speck noise";
	mNoise = own(rhi->createTexture(noise, hashes.data()));
	SamplerDesc repeat;
	repeat.minFilter = FilterMode::Nearest;
	repeat.magFilter = FilterMode::Nearest;
	repeat.addressU = AddressMode::Repeat;
	repeat.addressV = AddressMode::Repeat;
	mRepeat = own(rhi->createSampler(repeat));

	DescriptorSetLayoutDesc layout;
	layout.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	layout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	layout.bindings.emplace_back(8, DescriptorType::CombinedImageSampler, ShaderStage::Vertex);
	layout.bindings.emplace_back(11, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex);
	layout.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex);
	layout.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Vertex | ShaderStage::Fragment);
	layout.bindings.emplace_back(16, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mLayout = own(rhi->createDescriptorSetLayout(layout));
	mSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mSets) {
		set = own(rhi->allocateDescriptorSet(mLayout));
	}

	mQuad = own(makeQuad());
	auto desc = quadPipeline();
	desc.depthStencilState.depthWrite = false;
	desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	// Premultiplied: a speck adds its light and hides as much of what is behind it as it covers.
	desc.blend.enabled = true;
	desc.blend.srcColor = BlendFactor::One;
	desc.blend.dstColor = BlendFactor::OneMinusSrcAlpha;
	desc.renderPass = mRenderPass;
	desc.descriptorSetLayouts = { mLayout };
	// Set 3, the application's frame data, for its hook (sfe_user_speck.glsl).
	UserFrameSet::instance().extend(desc);
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/particle_sprite.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/particle_sprite.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void ParticleSpritePass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto& frame = renderDataHandle.frame;
	const auto particles = frame.buffer(FrameId::ParticleBuffer);
	SFE::Render::SfeSpriteBlock params{};
	if (!mPipeline || !particles) {
		return;
	}
	// The particles' instances first, then the fields' specks: those past kCapacity; the particles' left out while none
	// lives.
	const bool alive = Particles::alive(Engine::instance()->animationClock());
	uint32_t specks = 0;
	const uint32_t fields = Particles::fields(params.fields, kCapacity, specks);
	if (!alive && specks == 0) {
		return;
	}
	params.sky = lightParams(renderDataHandle);
	const auto* csm = frame.data<CsmFrame>(FrameId::Csm);
	const auto shadow = frame.texture(FrameId::ShadowCsm);
	const auto sceneDepth = frame.texture(FrameId::SceneDepth);
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	if (!fbo || !csm || !shadow || !sceneDepth) {
		return;
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	params.view[0] = static_cast<float>((std::max)(1, screen.postW));
	params.view[1] = static_cast<float>((std::max)(1, screen.postH));
	params.view[2] = static_cast<float>(csm->shadowCascades.size());
	params.view[3] = renderDataHandle.graphics.sunIntensity;
	params.sunFrom[0] = static_cast<float>(csm->firstWhole);
	const int lights = sceneLights(renderDataHandle, params.lights);
	params.counts = { fields, static_cast<uint32_t>(lights), kCapacity, 0u };

	auto* rhi = Engine::instance()->rhi();
	const auto matrices = Utils::allocMatrices(csm->lightSpaceMatrices, CsmFrame::kMaxCascades);
	const auto block = rhi->allocTransient(params);
	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 1, .buffers{ { particles } } },
		{ .set = set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = set, .binding = 8, .images{ { shadow, frame.sampler(FrameId::ShadowCsm) } } },
		{ .set = set, .binding = 11, .buffers{ { matrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } },
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(SFE::Render::SfeSpriteBlock) } } },
		{ .set = set, .binding = 4, .images{ { sceneDepth, frame.sampler(FrameId::SceneDepth) } } },
		{ .set = set, .binding = 16, .images{ { mNoise, mRepeat } } },
	});

	RenderPassBeginInfo begin;
	begin.renderPass = mRenderPass;
	begin.framebuffer = fbo;
	begin.width = screen.postW;
	begin.height = screen.postH;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindVertexBuffer(cmd, 0, mQuad);
	const uint32_t offsets[] = { matrices.offset, block.offset };
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1, offsets, 2);
	UserFrameSet::instance().bind(cmd, mPipeline);
	const uint32_t first = alive ? 0u : kCapacity;
	rhi->cmdDraw(cmd, 6, kCapacity + specks - first, 0, first);
	rhi->cmdEndRenderPass(cmd);
}

namespace {
	SFE::Render::SamplerHandle linearSampler() {
		SFE::Render::SamplerDesc linear;
		linear.minFilter = SFE::Render::FilterMode::Linear;
		linear.magFilter = SFE::Render::FilterMode::Linear;
		linear.addressU = SFE::Render::AddressMode::ClampToEdge;
		linear.addressV = SFE::Render::AddressMode::ClampToEdge;
		return SFE::Engine::instance()->rhi()->createSampler(linear);
	}

	// A pass over the whole picture into `renderPass`, `fragment` drawing it: its quad's corners and where in the picture
	// each is. Its modules kept in `shaders`.
	SFE::Render::GraphicsPipelineDesc screenPipeline(SFE::Render::RenderPassHandle renderPass, SFE::Render::DescriptorSetLayoutHandle layout,
		const char* fragment, std::vector<SFE::Render::Held<SFE::Render::ShaderModuleHandle>>& shaders) {
		using namespace SFE::Render;
		auto* rhi = SFE::Engine::instance()->rhi();
		GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(SFE::Vertex2D)), VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(SFE::Vertex2D, position)), false);
		desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(SFE::Vertex2D, texCoords)), false);
		desc.topology = PrimitiveTopology::Triangles;
		desc.cullMode = CullMode::None;
		desc.depthStencilState.depthTest = false;
		desc.depthStencilState.depthWrite = false;
		desc.renderPass = renderPass;
		desc.descriptorSetLayouts = { layout };
		desc.shaders.vertex = keep(shaders, rhi->loadShader(ShaderStage::Vertex, "shaders/deferred_shading.vs"));
		desc.shaders.fragment = keep(shaders, rhi->loadShader(ShaderStage::Fragment, fragment));
		return desc;
	}
}

void ParticleLiquidPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	RenderPassDesc field;
	field.colorAttachmentCount = 4;
	field.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RGBA16F };
	field.colorAttachments[1] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RG32F };
	field.colorAttachments[2] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RGBA16F };
	field.colorAttachments[3] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RG16F };
	mFieldPass = own(rhi->createRenderPass(field));
	mGBufferPass = own(rhi->createRenderPass(gBufferPassDesc(true)));
	mLinear = own(linearSampler());
	resize(renderDataHandle);

	DescriptorSetLayoutDesc fieldLayout;
	fieldLayout.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Vertex);
	fieldLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	fieldLayout.bindings.emplace_back(4, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mFieldLayout = own(rhi->createDescriptorSetLayout(fieldLayout));
	DescriptorSetLayoutDesc opaqueLayout;
	for (const uint32_t binding : { 0u, 1u, 2u, 3u }) {
		opaqueLayout.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	}
	opaqueLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	mOpaqueLayout = own(rhi->createDescriptorSetLayout(opaqueLayout));
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mFieldSets.push_back(own(rhi->allocateDescriptorSet(mFieldLayout)));
		mOpaqueSets.push_back(own(rhi->allocateDescriptorSet(mOpaqueLayout)));
	}

	mQuad = own(makeQuad());
	// Every ball adds its liquid to the field, whatever is in front of it there.
	auto balls = quadPipeline();
	balls.depthStencilState.depthTest = false;
	balls.depthStencilState.depthWrite = false;
	balls.blend.enabled = true;
	balls.blend.srcColor = BlendFactor::One;
	balls.blend.dstColor = BlendFactor::One;
	balls.renderPass = mFieldPass;
	balls.descriptorSetLayouts = { mFieldLayout };
	balls.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/particle_liquid.vs"));
	balls.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/particle_liquid.fs"));
	mField = own(rhi->createGraphicsPipeline(balls));

	// Its surface into the G-buffer, hiding what is further there.
	auto opaque = screenPipeline(mGBufferPass, mOpaqueLayout, "shaders/particle_liquid_gbuffer.fs", mShaders);
	opaque.depthStencilState.depthTest = true;
	opaque.depthStencilState.depthWrite = true;
	opaque.depthStencilState.depthCompareOp = CompareOp::Greater;
	mOpaque = own(rhi->createGraphicsPipeline(opaque));
}

void ParticleLiquidPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto& resources = *renderDataHandle.resources;
	mFieldFbo.reset();
	mHow = resources.target(name() + ".how", { TextureFormat::RGBA16F });
	mWhere = resources.target(name() + ".where", { TextureFormat::RG32F });
	mFacing = resources.target(name() + ".facing", { TextureFormat::RGBA16F });
	mMoving = resources.target(name() + ".moving", { TextureFormat::RG16F });
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	FramebufferDesc fb;
	fb.width = static_cast<uint32_t>((std::max)(1, screen.renderW));
	fb.height = static_cast<uint32_t>((std::max)(1, screen.renderH));
	fb.renderPass = mFieldPass;
	fb.colorAttachments = { { mHow.get() }, { mWhere.get() }, { mFacing.get() }, { mMoving.get() } };
	mFieldFbo = own(Engine::instance()->rhi()->createFramebuffer(fb));
}

void ParticleLiquidPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto& frame = renderDataHandle.frame;
	// None where it lays none this frame: what the clear liquid reads is never the field of a frame before.
	for (const auto* id : { FrameId::LiquidHow, FrameId::LiquidWhere, FrameId::LiquidFacing }) {
		frame.set(id, {});
	}
	const auto particles = frame.buffer(FrameId::ParticleBuffer);
	const auto depth = frame.texture(FrameId::GBufferDepth);
	const auto gBuffer = frame.framebuffer(FrameId::GBufferFbo);
	if (!mField || !mOpaque || !particles || !depth || !gBuffer || !Particles::liquid(Engine::instance()->animationClock())) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	const auto slot = rhi->frameInFlight() % mFieldSets.size();
	const DescriptorSetHandle fieldSet = mFieldSets[slot];
	const DescriptorSetHandle opaqueSet = mOpaqueSets[slot];
	rhi->updateDescriptorSets({
		{ .set = fieldSet, .binding = 1, .buffers{ { particles } } },
		{ .set = fieldSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = fieldSet, .binding = 4, .images{ { depth, frame.sampler(FrameId::GBufferDepth) } } },
		{ .set = opaqueSet, .binding = 0, .images{ { mHow, mLinear } } },
		{ .set = opaqueSet, .binding = 1, .images{ { mFacing, mLinear } } },
		{ .set = opaqueSet, .binding = 2, .images{ { mWhere, mLinear } } },
		{ .set = opaqueSet, .binding = 3, .images{ { mMoving, mLinear } } },
		{ .set = opaqueSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
	});

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo field;
	field.renderPass = mFieldPass;
	field.framebuffer = mFieldFbo;
	field.width = screen.renderW;
	field.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, field);
	rhi->cmdBindPipeline(cmd, mField);
	rhi->cmdBindVertexBuffer(cmd, 0, mQuad);
	rhi->cmdBindDescriptorSets(cmd, mField, 0, &fieldSet, 1);
	rhi->cmdDraw(cmd, 6, kCapacity);
	rhi->cmdEndRenderPass(cmd);

	RenderPassBeginInfo opaque;
	opaque.renderPass = mGBufferPass;
	opaque.framebuffer = gBuffer;
	opaque.width = screen.renderW;
	opaque.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, opaque);
	rhi->cmdBindPipeline(cmd, mOpaque);
	rhi->cmdBindDescriptorSets(cmd, mOpaque, 0, &opaqueSet, 1);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);

	frame.set(FrameId::LiquidHow, { .texture = mHow });
	frame.set(FrameId::LiquidWhere, { .texture = mWhere });
	frame.set(FrameId::LiquidFacing, { .texture = mFacing });
}

void ParticleClearLiquidPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	mSurfacePass = own(createFinalDepthRenderPass());
	mLinear = own(linearSampler());
	resize(renderDataHandle);
	DescriptorSetLayoutDesc surfaceLayout;
	for (const uint32_t binding : { 0u, 1u, 2u, 3u, 4u, 6u, 7u, 8u, 9u, 10u }) {
		surfaceLayout.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	}
	surfaceLayout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Fragment);
	surfaceLayout.bindings.emplace_back(11, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	surfaceLayout.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	mSurfaceLayout = own(rhi->createDescriptorSetLayout(surfaceLayout));
	for (uint32_t i = 0; i < (std::max)(1u, rhi->framesInFlight()); ++i) {
		mSurfaceSets.push_back(own(rhi->allocateDescriptorSet(mSurfaceLayout)));
	}
	mSurface = own(rhi->createGraphicsPipeline(screenPipeline(mSurfacePass, mSurfaceLayout, "shaders/particle_liquid_surface.fs", mShaders)));
}

void ParticleClearLiquidPass::resize(SystemsModule::RenderData& renderDataHandle) {
	// After the temporal resolve: where it draws the picture up, a copy of its own at that size (the shared one is the
	// render's, for the water and the glass before it).
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const bool up = screen.postW != screen.renderW || screen.postH != screen.renderH;
	screenTarget(*renderDataHandle.resources, up ? name() + ".copy" : std::string(kSceneCopy), mCopy, mCopyFbo, {},
		TextureFormat::RGBA16F, 1, up);
}

void ParticleClearLiquidPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto& frame = renderDataHandle.frame;
	const auto how = frame.texture(FrameId::LiquidHow);
	const auto where = frame.texture(FrameId::LiquidWhere);
	const auto facing = frame.texture(FrameId::LiquidFacing);
	SFE::Render::SfeLiquidBlock params{};
	if (!mSurface || !how || !where || !facing) {
		return;
	}
	params.sky = lightParams(renderDataHandle);
	const auto* csm = frame.data<CsmFrame>(FrameId::Csm);
	const auto shadow = frame.texture(FrameId::ShadowCsm);
	const auto sceneDepth = frame.texture(FrameId::SceneDepth);
	const auto finalFbo = frame.framebuffer(FrameId::Final);
	const auto fbo = mTargets.get(renderDataHandle, mSurfacePass);
	const auto irradiance = frame.texture(FrameId::IblIrradiance);
	const auto prefilter = frame.texture(FrameId::IblPrefilter);
	const auto brdf = frame.texture(FrameId::IblBrdf);
	if (!fbo || !finalFbo || !csm || !shadow || !sceneDepth || !irradiance || !prefilter || !brdf) {
		return;
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	params.view[2] = static_cast<float>(csm->shadowCascades.size());
	params.view[3] = renderDataHandle.graphics.iblStrength;
	params.sunFrom[0] = static_cast<float>(csm->firstWhole);
	params.shade[0] = renderDataHandle.graphics.ssao ? 1.f : 0.f;
	params.shade[1] = csm->shadowsIntensity;
	params.shade[2] = renderDataHandle.graphics.shadowAmbient;

	auto* rhi = Engine::instance()->rhi();
	const auto matrices = Utils::allocMatrices(csm->lightSpaceMatrices, CsmFrame::kMaxCascades);
	const auto block = rhi->allocTransient(params);
	const DescriptorSetHandle surfaceSet = mSurfaceSets[rhi->frameInFlight() % mSurfaceSets.size()];
	const auto sceneSampler = frame.sampler(FrameId::SceneDepth);
	// The scene's AO, as the lighting takes it (LightingPass): none without it.
	auto ao = frame.texture(FrameId::SsaoBlur);
	auto aoSampler = frame.sampler(FrameId::SsaoBlur);
	if (!ao) {
		if (const auto* white = SFE::Render::whiteTexel()) {
			ao = white->texture;
			aoSampler = white->sampler;
		}
	}
	rhi->updateDescriptorSets({
		{ .set = surfaceSet, .binding = 0, .images{ { how, mLinear } } },
		{ .set = surfaceSet, .binding = 1, .images{ { facing, mLinear } } },
		{ .set = surfaceSet, .binding = 2, .images{ { where, mLinear } } },
		{ .set = surfaceSet, .binding = 3, .images{ { mCopy, mLinear } } },
		{ .set = surfaceSet, .binding = 4, .images{ { sceneDepth, sceneSampler } } },
		{ .set = surfaceSet, .binding = 6, .images{ { ao, aoSampler } } },
		{ .set = surfaceSet, .binding = 7, .images{ { irradiance, frame.sampler(FrameId::IblIrradiance) } } },
		{ .set = surfaceSet, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = surfaceSet, .binding = 8, .images{ { shadow, frame.sampler(FrameId::ShadowCsm) } } },
		{ .set = surfaceSet, .binding = 11, .buffers{ { matrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } },
		{ .set = surfaceSet, .binding = 15, .buffers{ { block.buffer, 0, sizeof(SFE::Render::SfeLiquidBlock) } } },
		{ .set = surfaceSet, .binding = 9, .images{ { prefilter, frame.sampler(FrameId::IblPrefilter) } } },
		{ .set = surfaceSet, .binding = 10, .images{ { brdf, frame.sampler(FrameId::IblBrdf) } } },
	});

	// The picture behind the liquid, for what is seen through it.
	rhi->cmdBlit(cmd, finalFbo, mCopyFbo, BlitMask::Color, BlitFilter::Nearest);

	RenderPassBeginInfo surface;
	surface.renderPass = mSurfacePass;
	surface.framebuffer = fbo;
	surface.width = screen.postW;
	surface.height = screen.postH;
	rhi->cmdBeginRenderPass(cmd, surface);
	rhi->cmdBindPipeline(cmd, mSurface);
	const uint32_t offsets[] = { matrices.offset, block.offset };
	rhi->cmdBindDescriptorSets(cmd, mSurface, 0, &surfaceSet, 1, offsets, 2);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}
