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
	for (const uint32_t binding : { 20u, 23u, 24u, 25u, 27u }) {
		cloudLayout.bindings.emplace_back(binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	}
	mCloudLayout = own(rhi->createDescriptorSetLayout(cloudLayout));
	mCloudSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mCloudSets) {
		set = own(rhi->allocateDescriptorSet(mCloudLayout));
	}
	auto cloudDesc = screenPipeline(mCloudPass, mCloudLayout);
	cloudDesc.depthStencilState.depthTest = false;
	cloudDesc.depthStencilState.depthWrite = false;
	cloudDesc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/atmosphere.vs"));
	cloudDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/sky_clouds.fs"));
	mCloudPipeline = own(rhi->createGraphicsPipeline(cloudDesc));

	resize(renderDataHandle);
}

void SkyPass::resize(SystemsModule::RenderData& renderDataHandle) {
	mCloudsDivisor = std::clamp(cloudsDivisor(), 1, 8);
	// The one of another size let go first: held, the shared target of that name stays as it was.
	mCloudFbo.reset();
	mClouds.reset();
	screenTarget(*renderDataHandle.resources, name() + ".clouds", mClouds, mCloudFbo, mCloudPass, TextureFormat::RGBA16F, mCloudsDivisor);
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
	const bool marched = mCloudPipeline && mClouds && mCloudFbo && sceneDepth && shape.texture && detail.texture && weather.texture;
	if (marched) {
		const DescriptorSetHandle set = mCloudSets[rhi->frameInFlight() % mCloudSets.size()];
		rhi->updateDescriptorSets({
			{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
			{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
			{ .set = set, .binding = 23, .images{ { shape.texture, shape.sampler } } },
			{ .set = set, .binding = 24, .images{ { detail.texture, detail.sampler } } },
			{ .set = set, .binding = 25, .images{ { weather.texture, weather.sampler } } },
			{ .set = set, .binding = 27, .images{ { sceneDepth, mNearest } } },
		});
		RenderPassBeginInfo begin;
		begin.renderPass = mCloudPass;
		begin.framebuffer = mCloudFbo;
		begin.width = static_cast<uint32_t>((std::max)(1, screen.renderW / mCloudsDivisor));
		begin.height = static_cast<uint32_t>((std::max)(1, screen.renderH / mCloudsDivisor));
		rhi->cmdBeginRenderPass(cmd, begin);
		rhi->cmdBindPipeline(cmd, mCloudPipeline);
		rhi->cmdBindDescriptorSets(cmd, mCloudPipeline, 0, &set, 1, &block.offset, 1);
		Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
	}

	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	// Not marched (their noise not loaded yet, its first frame or two), the sky's own table in their place, read as
	// none (sky.fs: its alpha 1 there is a sky colour's, so it is told apart by `marched`).
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
		{ .set = set, .binding = 21, .images{ { clouds.texture ? clouds.texture : skyLut.texture, clouds.sampler ? clouds.sampler : skyLut.sampler } } },
		{ .set = set, .binding = 26, .images{ { marched ? TextureHandle(mClouds) : skyLut.texture, mLinear } } },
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
