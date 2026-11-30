#include "SkyPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// SkyBlock as sky_clouds.fs reads it: the sky's own, then what carrying the clouds over takes. std140.
	struct CloudBlock {
		SFE::Render::Atmosphere::SkyParams sky;
		SFE::Math::Mat4 turnBefore;
		int32_t carry[4]{};
		int32_t target[4]{};
	};
	static_assert(sizeof(CloudBlock) == sizeof(SFE::Render::Atmosphere::SkyParams) + 96);

	// The texel of each two by two of the clouds' target marched, frame after frame: each next one across from the last.
	constexpr int32_t kMarchOrder[4][2] = { { 0, 0 }, { 1, 1 }, { 1, 0 }, { 0, 1 } };
	// Metres the eye may go in a frame with the clouds still carried over: past that (a teleport) nothing is carried.
	constexpr float kCloudsJump = 20.f;

	// How many times smaller than the picture the clouds' target is, each way.
	int& cloudsDivisor() {
		static int& divisor = SFE::Params::value("Clouds", "scale down", 2, {
			.help = "How many times smaller than the picture, each way, the clouds are marched: 1 every pixel (four times dearer than 2), "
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

	DescriptorSetLayoutDesc cloudLayout;
	cloudLayout.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	for (const uint32_t binding : { 20u, 23u, 24u, 25u, 27u, 28u }) {
		cloudLayout.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	}
	mCloudLayout = own(rhi->createDescriptorSetLayout(cloudLayout));
	mCloudSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mCloudSets) {
		set = own(rhi->allocateDescriptorSet(mCloudLayout));
	}
	mFillSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mFillSets) {
		set = own(rhi->allocateDescriptorSet(mCloudLayout));
	}
	auto cloudDesc = screenPipeline(mCloudPass, mCloudLayout);
	cloudDesc.depthStencilState.depthTest = false;
	cloudDesc.depthStencilState.depthWrite = false;
	cloudDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/atmosphere.vs"));
	cloudDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_clouds.fs"));
	mCloudPipeline = own(rhi->createGraphicsPipeline(cloudDesc));
	cloudDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_clouds_fill.fs"));
	mFillPipeline = own(rhi->createGraphicsPipeline(cloudDesc));

	resize(renderDataHandle);
}

void SkyPass::resize(SystemsModule::RenderData& renderDataHandle) {
	mCloudsDivisor = std::clamp(cloudsDivisor(), 1, 8);
	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	// Even each way, so that the target is two by twos (sky_clouds.fs: the four pixels of a two by two share a march).
	mCloudsWidth = static_cast<uint32_t>(((std::max)(1, screen.renderW / mCloudsDivisor) + 1) & ~1);
	mCloudsHeight = static_cast<uint32_t>(((std::max)(1, screen.renderH / mCloudsDivisor) + 1) & ~1);
	const auto target = [&](Held<TextureHandle>& texture, Held<FramebufferHandle>& framebuffer) {
		framebuffer.reset();
		TextureDesc desc;
		desc.width = mCloudsWidth;
		desc.height = mCloudsHeight;
		desc.format = TextureFormat::RGBA16F;
		desc.usage = TextureUsage::ColorAttachment | TextureUsage::Sampled;
		texture = own(rhi->createTexture(desc));
		FramebufferDesc fb;
		fb.width = mCloudsWidth;
		fb.height = mCloudsHeight;
		fb.renderPass = mCloudPass;
		fb.colorAttachments = { { texture.get() } };
		framebuffer = own(rhi->createFramebuffer(fb));
	};
	for (size_t i = 0; i < mClouds.size(); ++i) {
		target(mClouds[i], mCloudFbos[i]);
	}
	target(mDrawn, mDrawnFbo);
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
	if (std::clamp(cloudsDivisor(), 1, 8) != mCloudsDivisor) {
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
	const bool marched = mCloudPipeline && mFillPipeline && mClouds[0] && mClouds[1] && mCloudFbos[0] && mCloudFbos[1] && mDrawnFbo
		&& sceneDepth && shape.texture && detail.texture && weather.texture;
	if (marched) {
		// Drawn carrying over from last frame's target, and filled into the other one.
		const uint32_t now = mNow ^ 1u;
		const Math::Mat4 turn = Math::inverse(params.invViewProj);
		const Math::Vec3 eye = renderDataHandle.mCameraPos;
		const bool carried = mCarried && Math::distance(eye, mEyeBefore) < kCloudsJump;
		const auto& marchedTexel = kMarchOrder[mFrame++ & 3u];
		const CloudBlock cloudBlock{ params, mTurnBefore, { carried ? 1 : 0, 0, marchedTexel[0], marchedTexel[1] },
			{ static_cast<int32_t>(mCloudsWidth), static_cast<int32_t>(mCloudsHeight), 0, 0 } };
		const auto cloudData = rhi->allocTransient(cloudBlock);
		const size_t slot = rhi->frameInFlight();
		// The same bindings for both, but for the target read: last frame's to carry over from, then the one drawn.
		const auto draw = [&](DescriptorSetHandle set, PipelineHandle pipeline, FramebufferHandle framebuffer, TextureHandle read) {
			rhi->updateDescriptorSets({
				{ .set = set, .binding = 15, .buffers{ { cloudData.buffer, 0, sizeof(CloudBlock) } } },
				{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
				{ .set = set, .binding = 23, .images{ { shape.texture, shape.sampler } } },
				{ .set = set, .binding = 24, .images{ { detail.texture, detail.sampler } } },
				{ .set = set, .binding = 25, .images{ { weather.texture, weather.sampler } } },
				{ .set = set, .binding = 27, .images{ { sceneDepth, mNearest } } },
				{ .set = set, .binding = 28, .images{ { read, mLinear } } },
			});
			RenderPassBeginInfo cloudBegin;
			cloudBegin.renderPass = mCloudPass;
			cloudBegin.framebuffer = framebuffer;
			cloudBegin.width = mCloudsWidth;
			cloudBegin.height = mCloudsHeight;
			rhi->cmdBeginRenderPass(cmd, cloudBegin);
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &set, 1, &cloudData.offset, 1);
			Utils::renderQuad(cmd);
			rhi->cmdEndRenderPass(cmd);
		};
		draw(mCloudSets[slot % mCloudSets.size()], mCloudPipeline, mDrawnFbo, mClouds[mNow]);
		draw(mFillSets[slot % mFillSets.size()], mFillPipeline, mCloudFbos[now], mDrawn);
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
	// none (sky.fs: its alpha 1 there is a sky colour's, so it is told apart by `marched`).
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
