#include "SkyPass.h"

#include <algorithm>
#include <initializer_list>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/LodRule.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// SkyBlock as sky_clouds.fs and sky_clouds_march.fs read it (sfe_sky_clouds.glsl): the sky's own, then what marching
	// a block's texel and carrying the others over takes. std140.
	struct CloudBlock {
		SFE::Render::Atmosphere::SkyParams sky;
		SFE::Math::Mat4 turnBefore;
		int32_t carry[4]{};
		int32_t target[4]{};
		float moved[4]{};
	};
	static_assert(sizeof(CloudBlock) == sizeof(SFE::Render::Atmosphere::SkyParams) + 112);

	// How many texels each way a block of the clouds' target is, one of them marched a frame.
	int& marchBlock() {
		static int& block = SFE::Params::value("Clouds", "march block", 4, {
			.help = "How many texels each way a block of the clouds' target is, one of them marched a frame in turn and the others carried "
				"over: 2 a quarter of them a frame, 4 a sixteenth (each texel up to 15 frames old, the clouds' edges lagging a touch as "
				"the eye moves fast), 1 every one.",
			.min = 1.f, .max = 4.f });
		return block;
	}

	// The texel of a block of the clouds' target marched `frame`: frame after frame each next one as far as can be from
	// those just marched (an ordered dither's order), every one in turn, for a block 1 to 4 texels a side.
	std::array<int32_t, 2> marchedTexel(const int block, const uint32_t frame) {
		static constexpr int32_t kTwo[4][2] = { { 0, 0 }, { 1, 1 }, { 1, 0 }, { 0, 1 } };
		static constexpr int32_t kThree[9][2] = { { 0, 0 }, { 1, 2 }, { 2, 1 }, { 2, 0 }, { 0, 2 }, { 1, 1 }, { 0, 1 }, { 1, 0 }, { 2, 2 } };
		static constexpr int32_t kFour[16][2] = { { 0, 0 }, { 2, 2 }, { 2, 0 }, { 0, 2 }, { 1, 1 }, { 3, 3 }, { 3, 1 }, { 1, 3 },
			{ 1, 0 }, { 3, 2 }, { 3, 0 }, { 1, 2 }, { 0, 1 }, { 2, 3 }, { 2, 1 }, { 0, 3 } };
		switch (block) {
		case 2: return { kTwo[frame % 4][0], kTwo[frame % 4][1] };
		case 3: return { kThree[frame % 9][0], kThree[frame % 9][1] };
		case 4: return { kFour[frame % 16][0], kFour[frame % 16][1] };
		default: return { 0, 0 };
		}
	}
	// Metres the eye may go in a frame with the clouds still carried over: past that (a teleport) nothing is carried.
	constexpr float kCloudsJump = 20.f;

	// How many times smaller than the picture the clouds' target is, each way, on a screen no more than 1080 lines high (as
	// the levels of detail are picked, LodRule): a frame taller is given the clouds of such a screen, their texels a share of
	// the sky, not of its pixels. At 4K they were marched for four times the texels, to the same look.
	int& cloudsDivisor() {
		static int& divisor = SFE::Params::value("Clouds", "scale down", 2, {
			.help = "How many times smaller than the picture, each way, the clouds are marched, the picture taken no more than 1080 lines high: 1 every pixel (four times dearer than 2), "
				"higher for a slower card, their edges softer.",
			.min = 1.f, .max = 4.f });
		return divisor;
	}

	SFE::Render::GraphicsPipelineDesc screenPipeline(SFE::Render::RenderPassHandle renderPass, SFE::Render::DescriptorSetLayoutHandle layout) {
		SFE::Render::GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(SFE::Vertex2D)), SFE::Render::VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, SFE::Render::VertexFormat::Float2, static_cast<uint32_t>(offsetof(SFE::Vertex2D, position)), false);
		desc.layout.attributes.emplace_back(1, 0, SFE::Render::VertexFormat::Float2, static_cast<uint32_t>(offsetof(SFE::Vertex2D, texCoords)), false);
		desc.topology = SFE::Render::PrimitiveTopology::Triangles;
		desc.cullMode = SFE::Render::CullMode::None;
		desc.renderPass = renderPass;
		desc.descriptorSetLayouts = { layout };
		return desc;
	}
}

void SkyPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	mRenderPass = own(createFinalDepthRenderPass());

	SamplerDesc linear;
	mLinear = own(rhi->createSampler(linear));
	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearest));

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	for (const uint32_t binding : { 20u, 21u, 26u }) {
		layoutDesc.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	}
	mLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mSets) {
		set = own(rhi->allocateDescriptorSet(mLayout));
	}

	auto desc = screenPipeline(mRenderPass, mLayout);
	desc.depthStencilState.depthTest = true;
	desc.depthStencilState.depthWrite = false;
	desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/atmosphere.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/atmosphere.fs"));
	mPipeline = own(rhi->createGraphicsPipeline(desc));

	RenderPassDesc cloudPass;
	cloudPass.colorAttachmentCount = 1;
	cloudPass.colorAttachments[0].loadOp = AttachmentLoadOp::DontCare;
	cloudPass.colorAttachments[0].storeOp = AttachmentStoreOp::Store;
	cloudPass.colorAttachments[0].format = TextureFormat::RGBA16F;
	mCloudPass = own(rhi->createRenderPass(cloudPass));

	// The march: the sky's table, the clouds' noises and the scene's depth. Laying it out: the scene's depth, last frame's
	// clouds and this frame's march.
	const auto layout = [&](std::initializer_list<uint32_t> images, Held<DescriptorSetLayoutHandle>& held, std::vector<Held<DescriptorSetHandle>>& sets) {
		DescriptorSetLayoutDesc desc;
		desc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
		for (const uint32_t binding : images) {
			desc.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
		}
		held = own(rhi->createDescriptorSetLayout(desc));
		sets.resize((std::max)(1u, rhi->framesInFlight()));
		for (auto& set : sets) {
			set = own(rhi->allocateDescriptorSet(held));
		}
	};
	layout({ 20u, 23u, 24u, 25u, 27u }, mMarchLayout, mMarchSets);
	layout({ 27u, 28u, 29u }, mCloudLayout, mCloudSets);
	const auto cloudPipeline = [&](DescriptorSetLayoutHandle setLayout, const char* fragment) {
		auto desc = screenPipeline(mCloudPass, setLayout);
		desc.depthStencilState.depthTest = false;
		desc.depthStencilState.depthWrite = false;
		desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/atmosphere.vs"));
		desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, fragment));
		return own(rhi->createGraphicsPipeline(desc));
	};
	mMarchPipeline = cloudPipeline(mMarchLayout, "shaders/sky_clouds_march.fs");
	mCloudPipeline = cloudPipeline(mCloudLayout, "shaders/sky_clouds.fs");

	resize(renderDataHandle);
}

void SkyPass::resize(SystemsModule::RenderData& renderDataHandle) {
	mCloudsDivisor = std::clamp(cloudsDivisor(), 1, 8);
	mMarchBlock = std::clamp(marchBlock(), 1, 4);
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const float lines = 2.f * Render::LodRule::sfeLodPixelsPerUnit(1.f);
	const float shrink = static_cast<float>(mCloudsDivisor) * (std::max)(1.f, static_cast<float>(screen.renderH) / lines);
	mCloudsWidth = static_cast<uint32_t>(((std::max)(1, static_cast<int>(static_cast<float>(screen.renderW) / shrink)) + 1) & ~1);
	mCloudsHeight = static_cast<uint32_t>(((std::max)(1, static_cast<int>(static_cast<float>(screen.renderH) / shrink)) + 1) & ~1);
	// A two by two a block, its four pixels sharing the march (sky_clouds_march.fs); the blocks at the far edges partly
	// past the target.
	const uint32_t block = static_cast<uint32_t>(mMarchBlock);
	mMarchedWidth = 2 * ((mCloudsWidth + block - 1) / block);
	mMarchedHeight = 2 * ((mCloudsHeight + block - 1) / block);
	const auto target = [&](const char* name, Held<TextureHandle>& texture, Held<FramebufferHandle>& framebuffer, uint32_t width, uint32_t height) {
		framebuffer.reset();
		TextureDesc desc;
		desc.width = width;
		desc.height = height;
		desc.format = TextureFormat::RGBA16F;
		desc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
		desc.debugName = name;
		texture = own(rhi->createTexture(desc));
		FramebufferDesc fb;
		fb.width = width;
		fb.height = height;
		fb.renderPass = mCloudPass;
		fb.colorAttachments = { { texture.get() } };
		framebuffer = own(rhi->createFramebuffer(fb));
	};
	for (size_t i = 0; i < mClouds.size(); ++i) {
		target("Clouds", mClouds[i], mCloudFbos[i], mCloudsWidth, mCloudsHeight);
	}
	target("Clouds marched", mMarched, mMarchedFbo, mMarchedWidth, mMarchedHeight);
	// What the targets held is not this size's: nothing carried over.
	mCarried = false;
}

void SkyPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	Atmosphere::SkyParams params;
	if (!mPipeline || !Atmosphere::skyParams(renderDataHandle, params)) {
		return;
	}
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	if (!fbo) {
		return;
	}
	if (std::clamp(cloudsDivisor(), 1, 8) != mCloudsDivisor || std::clamp(marchBlock(), 1, 4) != mMarchBlock) {
		resize(renderDataHandle);
	}

	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto block = rhi->allocTransient(params);
	const auto skyLut = Atmosphere::skyTexture();
	const auto clouds = Atmosphere::cloudTexture();

	// The clouds, into their own target: for its pixels with any of the sky round them (SceneDepth, 1 where nothing
	// was drawn), none for the rest.
	const auto sceneDepth = renderDataHandle.frame.texture(FrameId::SceneDepth);
	const auto shape = Atmosphere::cloudShape();
	const auto detail = Atmosphere::cloudDetail();
	const auto weather = Atmosphere::cloudWeather();
	const bool marched = mMarchPipeline && mCloudPipeline && mClouds[0] && mClouds[1] && mCloudFbos[0] && mCloudFbos[1] && mMarched
		&& mMarchedFbo && sceneDepth && shape.texture && detail.texture && weather.texture;
	if (marched) {
		// Marched, then laid out on this frame's target carrying over from last frame's.
		const uint32_t now = mNow ^ 1u;
		const Math::Mat4 turn = Math::inverse(params.invViewProj);
		const Math::Vec3 eye = renderDataHandle.mCameraPos;
		const bool carried = mCarried && Math::distance(eye, mEyeBefore) < kCloudsJump;
		const auto texel = marchedTexel(mMarchBlock, mFrame++);
		const Math::Vec3 moved = carried ? eye - mEyeBefore : Math::Vec3{ 0.f };
		const CloudBlock cloudBlock{ params, mTurnBefore, { carried ? 1 : 0, 0, texel[0], texel[1] },
			{ static_cast<int32_t>(mCloudsWidth), static_cast<int32_t>(mCloudsHeight), mMarchBlock, 0 }, { moved.x, moved.y, moved.z, 0.f } };
		const auto cloudData = rhi->allocTransient(cloudBlock);
		const size_t slot = rhi->frameInFlight();
		const auto draw = [&](DescriptorSetHandle set, PipelineHandle pipeline, FramebufferHandle framebuffer, uint32_t width, uint32_t height) {
			RenderPassBeginInfo cloudBegin;
			cloudBegin.renderPass = mCloudPass;
			cloudBegin.framebuffer = framebuffer;
			cloudBegin.width = width;
			cloudBegin.height = height;
			rhi->cmdBeginRenderPass(cmd, cloudBegin);
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1, &cloudData.offset, 1);
			Utils::renderQuad(cmd);
			rhi->cmdEndRenderPass(cmd);
		};
		const DescriptorSetHandle marchSet = mMarchSets[slot % mMarchSets.size()];
		rhi->updateDescriptorSets({
			{ .set = marchSet, .binding = 15, .buffers{ { cloudData.buffer, 0, sizeof(CloudBlock) } } },
			{ .set = marchSet, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
			{ .set = marchSet, .binding = 23, .images{ { shape.texture, shape.sampler } } },
			{ .set = marchSet, .binding = 24, .images{ { detail.texture, detail.sampler } } },
			{ .set = marchSet, .binding = 25, .images{ { weather.texture, weather.sampler } } },
			{ .set = marchSet, .binding = 27, .images{ { sceneDepth, mNearest } } },
		});
		draw(marchSet, mMarchPipeline, mMarchedFbo, mMarchedWidth, mMarchedHeight);
		const DescriptorSetHandle cloudSet = mCloudSets[slot % mCloudSets.size()];
		rhi->updateDescriptorSets({
			{ .set = cloudSet, .binding = 15, .buffers{ { cloudData.buffer, 0, sizeof(CloudBlock) } } },
			{ .set = cloudSet, .binding = 27, .images{ { sceneDepth, mNearest } } },
			{ .set = cloudSet, .binding = 28, .images{ { mClouds[mNow], mLinear } } },
			{ .set = cloudSet, .binding = 29, .images{ { mMarched, mNearest } } },
		});
		draw(cloudSet, mCloudPipeline, mCloudFbos[now], mCloudsWidth, mCloudsHeight);
		mNow = now;
		mTurnBefore = turn;
		mEyeBefore = eye;
		mCarried = true;
	}
	else {
		mCarried = false;
	}

	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	// Not marched (their noise not loaded yet, its first frame or two), the sky's own table in their place, read as
	// none (atmosphere.fs: its alpha 1 there is a sky colour's, so it is told apart by `marched`).
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
		{ .set = set, .binding = 21, .images{ { clouds.texture ? clouds.texture : skyLut.texture, clouds.sampler ? clouds.sampler : skyLut.sampler } } },
		{ .set = set, .binding = 26, .images{ { marched ? TextureHandle(mClouds[mNow]) : skyLut.texture, mLinear } } },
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
