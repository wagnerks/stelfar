#include "MediaPass.h"
#include "VolumeLightPass.h"

#include <algorithm>

#include "assetsModule/modelModule/Vertex.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "mathModule/MatrixOperations.h"
#include "renderModule/Environment.h"
#include "renderModule/SceneLights.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// std140, shared with media.fs (SfeMedium, sfe_medium.glsl).
	struct GpuMedium {
		float originRadius[4]{};
		float optical[4]{}; // inner radius, scale height, scattering, absorption
		float tintPhase[4]{};
		float axisShape[4]{};
		float noise[4]{};
		float noiseScale[4]{};
		float toLocal[3][4]{};
	};
	constexpr size_t kOtherLights = 3;
	constexpr size_t kMedia = 16;
	struct MediaParams {
		SFE::Render::LightParams lights;
		float view[4]{}; // far plane, gain on the environment, other lights, media
		float light[4]{}; // the key light's radiance, shadow grid reach (zero if absent)
		float otherToLight[kOtherLights][4]{};
		float otherRadiance[kOtherLights][4]{};
		GpuMedium media[kMedia]{};
	};
	static_assert(sizeof(GpuMedium) == 144 && sizeof(MediaParams) % 16 == 0);

	using namespace SFE;
	auto volumes() {
		return ECSHandler::registry().view<const ComponentsModule::MediumComponent, const ComponentsModule::TransformComponent>();
	}

	bool lit(const ComponentsModule::MediumComponent& medium) {
		return medium.density > 0.f && (medium.scattering > 0.f || medium.absorption > 0.f);
	}

	GpuMedium gpuMedium(const ComponentsModule::MediumComponent& m, const Math::Mat4& transform) {
		GpuMedium g;
		const auto origin = Math::Vec3{ transform[3][0], transform[3][1], transform[3][2] };
		const auto axis = Math::normalize(Math::Vec3{ transform[1][0], transform[1][1], transform[1][2] });
		const auto toLocal = Math::inverseAffine(transform);
		const float shape = m.shape == ComponentsModule::MediumComponent::Shape::Shell ? 1.f
			: m.shape == ComponentsModule::MediumComponent::Shape::Box ? 2.f : 0.f;
		const float radius = (std::max)(m.radius, 0.f);
		g = {
			{ origin.x, origin.y, origin.z, radius },
			{ std::clamp(m.innerRadius, 0.f, radius), (std::max)(0.f, m.scaleHeight),
				m.density * (std::max)(0.f, m.scattering), m.density * (std::max)(0.f, m.absorption) },
			{ m.color.x, m.color.y, m.color.z, std::clamp(m.anisotropy, -0.95f, 0.95f) },
			{ axis.x, axis.y, axis.z, shape },
			{ m.noiseVelocity.x, m.noiseVelocity.y, m.noiseVelocity.z, std::clamp(m.noiseStrength, 0.f, 1.f) },
			{ (std::max)(m.noiseScale, 0.f), 0.f, 0.f, 0.f },
		};
		for (int row = 0; row < 3; ++row) {
			for (int column = 0; column < 4; ++column) {
				g.toLocal[row][column] = toLocal[column][row];
			}
		}
		return g;
	}
}

bool MediaPass::active(const SystemsModule::RenderData& data) {
	if (data.graphics.volumetric) {
		return true;
	}
	for (const auto& [id, medium, transform] : volumes()) {
		if (medium && transform && lit(*medium)) {
			return true;
		}
	}
	return false;
}

void MediaPass::gather(SystemsModule::RenderData&) {
	mVolumes.clear();
	for (const auto& [id, medium, transform] : volumes()) {
		if (medium && transform && lit(*medium)) {
			mVolumes.push_back({ *medium, transform->getTransform() });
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
	// What the application's medium hook (sfe_user_medium.glsl) reads of its own is in the user frame set, set 3.
	UserFrameSet::instance().extend(desc);
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void MediaPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	MediaParams params{};
	const auto grid = renderDataHandle.frame.texture(VolumeLightPass::kLight);
	if (!mPipeline || (mVolumes.empty() && !grid)) {
		return;
	}
	const auto fbo = mTargets.get(renderDataHandle, mRenderPass);
	const auto position = renderDataHandle.frame.texture(FrameId::SceneDepth);
	if (!fbo || !position) {
		return;
	}
	const auto environment = Environment::map();
	params.lights = lightParams(renderDataHandle);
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
	for (size_t i = 1; i < lights.size() && others < kOtherLights; ++i, ++others) {
		const auto& l = lights[i];
		std::copy_n(&l.toLight.x, 3, params.otherToLight[others]);
		std::copy_n(&l.radiance.x, 3, params.otherRadiance[others]);
	}
	params.view[2] = static_cast<float>(others);
	size_t count = 0;
	for (const auto& volume : mVolumes) {
		if (count == kMedia) {
			break;
		}
		params.media[count++] = gpuMedium(volume.medium, volume.transform);
	}
	params.view[3] = static_cast<float>(count);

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
