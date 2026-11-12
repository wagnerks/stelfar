#include "SkyPass.h"

#include <algorithm>
#include <cmath>

#include "assetsModule/modelModule/Vertex.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/RenderResources.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// Mirrors CloudFrame in clouds.fs. std140.
	struct CloudFrame {
		SFE::Math::Mat4 viewProjBefore; // last frame's, unjittered: where a direction was on its screen
		float frame[4]{};               // x the frame's number, y 1 to start over, zw the target's size in pixels
	};

	// Metres the eye may go in a frame with the clouds still followed: past that (a teleport) they start over.
	constexpr float kCloudsJump = 50.f;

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

	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	mNearest = own(rhi->createSampler(nearest));

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(20, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(21, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(25, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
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
	cloudLayout.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	for (const uint32_t binding : { 20u, 23u, 24u, 25u, 26u, 27u }) {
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
	cloudDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/clouds.fs"));
	mCloudPipeline = own(rhi->createGraphicsPipeline(cloudDesc));

	resize(renderDataHandle);
}

void SkyPass::resize(SystemsModule::RenderData& renderDataHandle) {
	auto& resources = *renderDataHandle.resources;
	screenTarget(resources, name() + ".clouds0", mClouds[0], mCloudFbos[0], mCloudPass, TextureFormat::RGBA16F);
	screenTarget(resources, name() + ".clouds1", mClouds[1], mCloudFbos[1], mCloudPass, TextureFormat::RGBA16F);
	// What the targets held is not this size's: the clouds start over.
	mFrame = 0;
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

	auto* rhi = Engine::instance()->rhi();
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	const auto block = rhi->allocTransient(params);
	const auto skyLut = Atmosphere::skyTexture();
	const auto clouds = Atmosphere::cloudTexture();

	// The clouds, into this frame's target from last frame's.
	const uint32_t now = mFrame & 1u;
	const auto sceneDepth = renderDataHandle.frame.texture(FrameId::SceneDepth);
	const auto shape = Atmosphere::cloudShape();
	const auto detail = Atmosphere::cloudDetail();
	const auto weather = Atmosphere::cloudWeather();
	const bool marched = mCloudPipeline && mClouds[now] && sceneDepth && shape.texture && detail.texture && weather.texture;
	if (marched) {
		const auto& eye = renderDataHandle.mCameraPos;
		const float moved = std::hypot(eye.x - mEyeBefore[0], eye.y - mEyeBefore[1], eye.z - mEyeBefore[2]);
		CloudFrame frame;
		// Last frame's camera, as this one's is (RenderData::prevPV; RenderMatrices::prevPVNoJitter is only the GPU's copy's).
		frame.viewProjBefore = renderDataHandle.prevPV;
		frame.frame[0] = static_cast<float>(mFrame % 4096u);
		frame.frame[1] = mFrame == 0 || moved > kCloudsJump ? 1.f : 0.f;
		frame.frame[2] = static_cast<float>(screen.renderW);
		frame.frame[3] = static_cast<float>(screen.renderH);
		mEyeBefore[0] = eye.x;
		mEyeBefore[1] = eye.y;
		mEyeBefore[2] = eye.z;
		const auto frameBlock = rhi->allocTransient(frame);
		const DescriptorSetHandle set = mCloudSets[rhi->frameInFlight() % mCloudSets.size()];
		rhi->updateDescriptorSets({
			{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
			{ .set = set, .binding = 16, .buffers{ { frameBlock.buffer, 0, sizeof(frame) } } },
			{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
			{ .set = set, .binding = 23, .images{ { shape.texture, shape.sampler } } },
			{ .set = set, .binding = 24, .images{ { detail.texture, detail.sampler } } },
			{ .set = set, .binding = 25, .images{ { weather.texture, weather.sampler } } },
			{ .set = set, .binding = 26, .images{ { mClouds[now ^ 1u], mNearest } } },
			{ .set = set, .binding = 27, .images{ { sceneDepth, mNearest } } },
		});
		RenderPassBeginInfo begin;
		begin.renderPass = mCloudPass;
		begin.framebuffer = mCloudFbos[now];
		begin.width = screen.renderW;
		begin.height = screen.renderH;
		rhi->cmdBeginRenderPass(cmd, begin);
		rhi->cmdBindPipeline(cmd, mCloudPipeline);
		const uint32_t offsets[] = { block.offset, frameBlock.offset }; // bindings 15, 16
		rhi->cmdBindDescriptorSets(cmd, mCloudPipeline, 0, &set, 1, offsets, 2);
		Utils::renderQuad(cmd);
		rhi->cmdEndRenderPass(cmd);
		++mFrame;
	}

	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	// Not marched this frame (their noise not loaded yet), the target holds what it last did: none at first, a target
	// being made cleared to nothing.
	const TextureHandle cloudsMarched = mClouds[now] ? TextureHandle(mClouds[now]) : skyLut.texture;
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
		{ .set = set, .binding = 21, .images{ { clouds.texture ? clouds.texture : skyLut.texture, clouds.sampler ? clouds.sampler : skyLut.sampler } } },
		{ .set = set, .binding = 25, .images{ { cloudsMarched, mNearest } } },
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
