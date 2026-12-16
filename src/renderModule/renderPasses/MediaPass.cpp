#include "MediaPass.h"
#include "VolumeLightPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// std140, shared with media.fs. Two slots are reserved for legacy scene layers.
	struct GpuMedium {
		float originRadius[4]{};
		float optical[4]{}; // inner radius, scale height, scattering, absorption
		float tintPhase[4]{};
	};
	struct MediaParams {
		SFE::Render::Atmosphere::SkyParams sky;
		float view[4]{}; // far plane, has environment, base height, medium count
		float light[4]{}; // directional radiance, shadow grid reach (zero if absent)
		GpuMedium media[18]{};
	};
	static_assert(sizeof(GpuMedium) == 48 && sizeof(MediaParams) % 16 == 0);

	using namespace SFE;
	auto volumes() {
		return ECSHandler::registry().view<const ComponentsModule::MediumComponent, const ComponentsModule::TransformComponent>();
	}
}

bool MediaPass::active(const SystemsModule::RenderData& data) {
	if (data.graphics.volumetric || Atmosphere::sceneSky(false)) {
		return true;
	}
	for (const auto& [id, medium, transform] : volumes()) {
		if (medium && transform && medium->density > 0.f) {
			return true;
		}
	}
	return false;
}

void MediaPass::gather(SystemsModule::RenderData&) {
	mVolumes.clear();
	for (const auto& [id, medium, transform] : volumes()) {
		if (medium && transform && medium->density > 0.f && medium->radius >= 0.f &&
			(medium->scattering > 0.f || medium->absorption > 0.f)) {
			mVolumes.push_back({ *medium, transform->getPos(true) });
		}
	}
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

	GraphicsPipelineDesc desc;
	desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex2D)), VertexInputRate::PerVertex);
	desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex2D, position)), false);
	desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex2D, texCoords)), false);
	desc.topology = PrimitiveTopology::Triangles;
	desc.cullMode = CullMode::None;
	desc.depthStencilState.depthTest = false;
	desc.depthStencilState.depthWrite = false;
	// The shader gives the light the fog adds and, in alpha, how much of what is behind it gets through.
	desc.blend.enabled = true;
	desc.blend.srcColor = BlendFactor::One;
	desc.blend.dstColor = BlendFactor::SrcAlpha;
	desc.renderPass = mRenderPass;
	desc.descriptorSetLayouts = { mLayout };
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/atmosphere.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/media.fs"));
	// What the application's mist hook (sfe_user_mist.glsl) reads of its own is in the user frame set, set 3.
	UserFrameSet::instance().extend(desc);
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void MediaPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	MediaParams params{};
	const auto sky = Atmosphere::sceneSky();
	const auto grid = renderDataHandle.frame.texture(VolumeLightPass::kLight);
	if (!mPipeline || (!sky && mVolumes.empty() && !grid)) {
		return;
	}
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	const auto position = renderDataHandle.frame.texture(FrameId::SceneDepth);
	if (!fbo || !position) {
		return;
	}
	const auto& eye = renderDataHandle.mCameraPos;
	params.sky.cameraPos[0] = eye.x;
	params.sky.cameraPos[1] = eye.y;
	params.sky.cameraPos[2] = eye.z;
	params.view[0] = renderDataHandle.cameraProjection.getFar();
	params.view[2] = renderDataHandle.mistBaseHeight;
	if (sky && Atmosphere::skyParams(renderDataHandle, params.sky)) {
		params.view[1] = 1.f;
		// The old scene's two height profiles use the same coefficients as explicit media.
		params.media[0] = { { 0, params.view[2], 0, 0 }, { 0, (std::max)(sky->mistHeight, 0.1f), sky->mist, 0 }, { 1, 1, 1, 0.55f } };
		params.media[1] = { { 0, params.view[2], 0, 0 }, { 0, 150, sky->haze, 0 }, { 1, 1, 1, 0.55f } };
	}
	if (const auto* csm = renderDataHandle.frame.data<CsmFrame>(FrameId::Csm)) {
		params.light[0] = csm->lightColor.x;
		params.light[1] = csm->lightColor.y;
		params.light[2] = csm->lightColor.z;
		params.light[3] = grid ? renderDataHandle.graphics.volumetricDistance : 0.f;
		if (!sky) {
			params.sky.toSun[0] = -csm->lightDirection.x;
			params.sky.toSun[1] = -csm->lightDirection.y;
			params.sky.toSun[2] = -csm->lightDirection.z;
			std::copy_n(params.light, 3, params.sky.sunColor);
		}
	}
	size_t count = 2;
	for (const auto& [m, p] : mVolumes) {
		if (count == std::size(params.media)) {
			break;
		}
		params.media[count++] = {
			{ p.x, p.y, p.z, m.radius },
			{ std::clamp(m.innerRadius, 0.f, m.radius), (std::max)(0.01f, m.scaleHeight),
				m.density * (std::max)(0.f, m.scattering), m.density * (std::max)(0.f, m.absorption) },
			{ m.color.x, m.color.y, m.color.z, std::clamp(m.anisotropy, -0.95f, 0.95f) }
		};
	}
	params.view[3] = static_cast<float>(count);

	auto* rhi = Engine::instance()->rhi();
	const auto block = rhi->allocTransient(params);
	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	const auto skyLut = sky ? Atmosphere::skyTexture() : Atmosphere::SkyTexture{};
	if (sky && !skyLut.texture) {
		return;
	}
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 1, .images{ { grid ? grid : position, mNearest } } },
		{ .set = set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = set, .binding = 7, .images{ { position, mNearest } } },
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture ? skyLut.texture : position, skyLut.texture ? skyLut.sampler : SamplerHandle(mNearest) } } },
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
