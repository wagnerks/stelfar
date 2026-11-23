#include "WaterPass.h"
#include "LightingPass.h"

#include <cmath>

#include <algorithm>
#include <utility>

#include "assetsModule/modelModule/Vertex.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/WaterComponent.h"
#include "renderModule/WaterSurface.h"
#include "core/ECSHandler.h"
#include "core/Params.h"
#include "assetsModule/TextureHandler.h"
#include "core/Engine.h"
#include "debugModule/Benchmark.h"
#include "renderModule/Atmosphere.h"
#include "renderModule/RenderResources.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace {
	// Mirrors WaterBlock in water.fs. std140.
	struct WaterParams {
		SFE::Render::Atmosphere::SkyParams sky;
		float surface[4]{}; // xz centre, y level, w half size
		float look[4]{};    // x clarity, yz 1 / render size, w 1 when the water looks for reflections on screen
		SFE::Math::Vec4 current{}; // xy the surface current (WaterComponent::current) on world x/z, metres a second; z the
		                           // sky's share left in the sun's shade (GraphicsSettings::shadowAmbient)
		float surf[4]{};           // x the fetch (WaterSurface::Vertex) under which the waves raise no surf, y over which
		                           // they raise all of it, metres
	};

	// How wide a water the waves need to break on its shore in surf, by the fetch the wind runs over: on a pond a few metres
	// across they are ripples and its shallows lie clear; the surf was drawn by the depth alone, and a pond's shelf a few
	// centimetres under the water was white all over.
	float& surfFrom() {
		static float& metres = SFE::Params::value("Water", "surf from", 30.f, { .help = "Metres of open water the wind "
			"runs over (the fetch) under which its waves raise no surf on the shore.", .min = 0.f, .max = 300.f });
		return metres;
	}
	float& surfFull() {
		static float& metres = SFE::Params::value("Water", "surf full", 80.f, { .help = "Metres of fetch over which the "
			"waves raise all the surf the wind gives.", .min = 0.f, .max = 600.f });
		return metres;
	}

	// The water the water's passes draw, given to `use`: the scene's first water surface with a place, in a scene with a
	// sky. False with no sky or no water. What makes the passes (waterUnderSky) and what they draw (waterParams).
	template <typename Use>
	bool sceneWater(Use&& use) {
		if (!SFE::Render::Atmosphere::sceneSky(false)) {
			return false;
		}
		for (const auto& [id, water, transform] : ECSHandler::registry().view<const SFE::ComponentsModule::WaterComponent, const SFE::ComponentsModule::TransformComponent>()) {
			if (water && transform) {
				use(water, transform);
				return true;
			}
		}
		return false;
	}

	// The scene's water under its sky, as the shaders take it: false with no sky or no water.
	bool waterParams(const SFE::SystemsModule::RenderData& renderData, WaterParams& params) {
		if (!SFE::Render::Atmosphere::skyParams(renderData, params.sky)) {
			return false;
		}
		return sceneWater([&](const auto& water, const auto& transform) {
			const auto pos = transform->getPos(true);
			params.surface[0] = pos.x;
			params.surface[1] = pos.y;
			params.surface[2] = pos.z;
			params.surface[3] = water->size * 0.5f;
			// Of a surface of varying height, what is over the eye: all the pass under it needs to know.
			if (SFE::Render::WaterSurface::has()) {
				params.surface[1] = SFE::Render::WaterSurface::levelAt(params.sky.cameraPos[0], params.sky.cameraPos[2]);
			}
			params.look[0] = (std::max)(water->clarity, 0.1f);
			const auto& screen = SFE::Engine::instance()->getWindow()->getScreenData();
			params.look[1] = 1.f / static_cast<float>((std::max)(1, screen.renderW));
			params.look[2] = 1.f / static_cast<float>((std::max)(1, screen.renderH));
			// The same switch as the rest of the scene's screen-space reflections: without it the water shows only the sky.
			params.look[3] = renderData.graphics.ssr ? 1.f : 0.f;
			// The scene's own wind, not the settings' look of it: what floats is carried by this one too.
			if (const auto wind = SFE::Render::Atmosphere::sceneWind(false)) {
				const auto current = water->current(*wind);
				params.current = { current.x, current.y, 0.f, 0.f };
			}
			params.current.z = renderData.graphics.shadowAmbient;
			params.surf[0] = surfFrom();
			params.surf[1] = (std::max)(surfFull(), surfFrom() + 1.f);
		});
	}

	void makeSamplers(SFE::Render::Held<SFE::Render::SamplerHandle>& nearest, SFE::Render::Held<SFE::Render::SamplerHandle>& linear) {
		using namespace SFE::Render;
		auto* rhi = SFE::Engine::instance()->rhi();
		SamplerDesc desc;
		desc.minFilter = FilterMode::Nearest;
		desc.magFilter = FilterMode::Nearest;
		desc.addressU = AddressMode::ClampToEdge;
		desc.addressV = AddressMode::ClampToEdge;
		nearest = own(rhi->createSampler(desc));
		desc.minFilter = FilterMode::Linear;
		desc.magFilter = FilterMode::Linear;
		linear = own(rhi->createSampler(desc));
	}
}

bool SFE::Render::RenderPasses::waterUnderSky(const SystemsModule::RenderData&) {
	return sceneWater([](const auto&, const auto&) {});
}

void WaterPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();

	makeSamplers(mNearest, mLinear);
	SamplerDesc ripple;
	ripple.minFilter = FilterMode::LinearMipmapLinear;
	ripple.magFilter = FilterMode::Linear;
	ripple.addressU = AddressMode::Repeat;
	ripple.addressV = AddressMode::Repeat;
	ripple.maxAnisotropy = 1.f;
	mRipple = own(rhi->createSampler(ripple));

	resize(renderDataHandle);

	mSurfacePass = own(createFinalDepthRenderPass());

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(6, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(7, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(8, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(9, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(10, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex | ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(20, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(21, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(22, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(23, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(24, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	mSurfaceLayout = own(rhi->createDescriptorSetLayout(layoutDesc));
	mSurfaceSets.resize((std::max)(1u, rhi->framesInFlight()));
	for (auto& set : mSurfaceSets) {
		set = own(rhi->allocateDescriptorSet(mSurfaceLayout));
	}

	GraphicsPipelineDesc desc;
	desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(WaterSurface::Vertex)), VertexInputRate::PerVertex);
	desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float3, static_cast<uint32_t>(offsetof(WaterSurface::Vertex, x)), false);
	desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(WaterSurface::Vertex, flowX)), false);
	desc.layout.attributes.emplace_back(2, 0, VertexFormat::Float, static_cast<uint32_t>(offsetof(WaterSurface::Vertex, fetch)), false);
	desc.topology = PrimitiveTopology::Triangles;
	desc.cullMode = CullMode::None;
	desc.depthStencilState.depthTest = true;
	desc.depthStencilState.depthWrite = false;
	desc.depthStencilState.depthCompareOp = CompareOp::GreaterEqual;
	desc.renderPass = mSurfacePass;
	desc.descriptorSetLayouts = { mSurfaceLayout };
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/water.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/water.fs"));
	// What the application's water hook (sfe_user_water.glsl) reads of its own is in the user frame set, set 3.
	UserFrameSet::instance().extend(desc);
	mSurfacePipeline = own(rhi->createGraphicsPipeline(desc));
}

void WaterPass::resize(SystemsModule::RenderData& renderDataHandle) {
	screenTarget(*renderDataHandle.resources, kSceneCopy, mSceneCopy, mSceneCopyFbo, {});
}

void WaterPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	WaterParams params;
	if (!mSurfacePipeline || !waterParams(renderDataHandle, params)) {
		return;
	}
	const auto finalFbo = renderDataHandle.frame.framebuffer(FrameId::Final);
	const auto surfaceFbo = mTargets.get(renderDataHandle, mSurfacePass);
	const auto sceneDepth = renderDataHandle.frame.texture(FrameId::SceneDepth);
	if (!finalFbo || !surfaceFbo || !sceneDepth) {
		return;
	}

	const auto& screen = Engine::instance()->getWindow()->getScreenData();

	auto* rhi = Engine::instance()->rhi();
	const DescriptorSetHandle set = mSurfaceSets[rhi->frameInFlight() % mSurfaceSets.size()];
	const auto block = rhi->allocTransient(params);
	const auto skyLut = Render::Atmosphere::skyTexture();
	const auto clouds = Render::Atmosphere::cloudTexture();
	// The clouds the water reflects, marched coarsely (sfeCloudsSeen): their shapes and where they are.
	const auto cloudShape = Render::Atmosphere::cloudShape();
	const auto cloudWeather = Render::Atmosphere::cloudWeather();
	// The fine ripple map; without it the water keeps the sum of waves alone, which is what it had before.
	const auto* ripple = AssetsModule::TextureHandler::instance()->loadTexture("textures/water/ripple.png");
	// The sun's shadow on it (sfe_sun_shadow.glsl): the lighting pass's block and the cascades' matrices. Without a
	// lighting pass the block is zero, the shadow's strength with it.
	const LightingPass* lighting = nullptr;
	for (const auto& pass : ECSHandler::getSystem<SystemsModule::RenderSystem>()->renderPasses()) {
		if ((lighting = dynamic_cast<const LightingPass*>(pass.get()))) {
			break;
		}
	}
	using ShadowBlock = std::remove_cvref_t<decltype(lighting->cascadedShadows())>;
	static const std::vector<Math::Mat4> noMatrices;
	const auto* csm = renderDataHandle.frame.data<CsmFrame>(FrameId::Csm);
	const auto shadows = rhi->allocTransient(lighting ? lighting->cascadedShadows() : ShadowBlock{});
	const auto lightMatrices = Utils::allocMatrices(csm ? csm->lightSpaceMatrices : noMatrices, CsmFrame::kMaxCascades);
	if (const auto csmDepth = renderDataHandle.frame.texture(FrameId::ShadowCsmDepth)) {
		rhi->updateDescriptorSets({ { .set = set, .binding = 8, .images{ { csmDepth, renderDataHandle.frame.sampler(FrameId::ShadowCsmDepth) } } } });
	}
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = set, .binding = 6, .images{ { mSceneCopy, mLinear } } },
		{ .set = set, .binding = 7, .images{ { sceneDepth, mNearest } } },
		{ .set = set, .binding = 9, .buffers{ { shadows.buffer, 0, sizeof(ShadowBlock) } } },
		{ .set = set, .binding = 10, .buffers{ { lightMatrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } },
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
		{ .set = set, .binding = 21, .images{ { clouds.texture ? clouds.texture : skyLut.texture, clouds.sampler ? clouds.sampler : skyLut.sampler } } },
		{ .set = set, .binding = 22, .images{ { ripple ? ripple->texture : skyLut.texture, ripple ? mRipple : skyLut.sampler } } },
		{ .set = set, .binding = 23, .images{ { cloudShape.texture, cloudShape.sampler } } },
		{ .set = set, .binding = 24, .images{ { cloudWeather.texture ? cloudWeather.texture : skyLut.texture, cloudWeather.sampler } } },
	});
	// The lit scene under and around the water, for the refraction and for what the reflected rays run into.
	rhi->cmdBlit(cmd, finalFbo, mSceneCopyFbo, BlitMask::Color, BlitFilter::Nearest);

	RenderPassBeginInfo begin;
	begin.renderPass = mSurfacePass;
	begin.framebuffer = surfaceFbo;
	begin.width = static_cast<uint32_t>(screen.renderW);
	begin.height = static_cast<uint32_t>(screen.renderH);
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mSurfacePipeline);
	// The dynamic offsets in binding order: 9, 10, 15.
	const uint32_t offsets[] = { shadows.offset, lightMatrices.offset, block.offset };
	rhi->cmdBindDescriptorSets(cmd, mSurfacePipeline, 0, &set, 1, offsets, 3);
	// The application's frame data, after the pass's own set (UserFrameSet::bind).
	UserFrameSet::instance().bind(cmd, mSurfacePipeline);
	{
		// The surface as triangles: the application's, or the level square of the scene's water.
		const float squareKey = params.surface[0] * 3.f + params.surface[1] * 5.f + params.surface[2] * 7.f + params.surface[3] * 11.f;
		const bool square = !WaterSurface::has();
		if (!mVertices || mVerticesVersion != WaterSurface::version() || (square && mVerticesSquare != squareKey)) {
			std::vector<WaterSurface::Vertex> built;
			if (square) {
				const float x0 = params.surface[0] - params.surface[3];
				const float x1 = params.surface[0] + params.surface[3];
				const float z0 = params.surface[2] - params.surface[3];
				const float z1 = params.surface[2] + params.surface[3];
				const float y = params.surface[1];
				// The square's fetch its own side.
				const float fetch = 2.f * params.surface[3];
				built = { { x0, y, z1, 0.f, 0.f, fetch }, { x0, y, z0, 0.f, 0.f, fetch }, { x1, y, z1, 0.f, 0.f, fetch },
					{ x1, y, z0, 0.f, 0.f, fetch }, { x1, y, z1, 0.f, 0.f, fetch }, { x0, y, z0, 0.f, 0.f, fetch } };
			}
			const auto& triangles = square ? built : WaterSurface::triangles();
			BufferDesc vertexDesc;
			vertexDesc.size = (std::max)(triangles.size() * sizeof(WaterSurface::Vertex), size_t{ 16 });
			vertexDesc.usage = BufferUsage::Vertex;
			vertexDesc.cpuAccess = CpuAccess::None;
			vertexDesc.debugName = "water surface";
			mVertices = own(rhi->createBuffer(vertexDesc, triangles.data()));
			mVertexCount = static_cast<uint32_t>(triangles.size());
			mVerticesVersion = WaterSurface::version();
			mVerticesSquare = squareKey;
		}
		rhi->cmdBindVertexBuffer(cmd, 0, mVertices, 0);
		rhi->cmdDraw(cmd, mVertexCount);
	}
	rhi->cmdEndRenderPass(cmd);
}

void UnderwaterPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto* rhi = Engine::instance()->rhi();
	makeSamplers(mNearest, mLinear);
	resize(renderDataHandle);
	mPass = own(createFinalDepthRenderPass());

	DescriptorSetLayoutDesc layoutDesc;
	layoutDesc.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(6, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(7, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
	layoutDesc.bindings.emplace_back(15, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex | ShaderStage::Fragment);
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
	desc.renderPass = mPass;
	desc.descriptorSetLayouts = { mLayout };
	desc.shaders.vertex = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, "shaders/ssao.vs"));
	desc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/water_under.fs"));
	// The water hook again (sfe_user_water.glsl): the application's frame data in set 3.
	UserFrameSet::instance().extend(desc);
	mPipeline = own(rhi->createGraphicsPipeline(desc));
}

void UnderwaterPass::resize(SystemsModule::RenderData& renderDataHandle) {
	screenTarget(*renderDataHandle.resources, kSceneCopy, mSceneCopy, mSceneCopyFbo, {});
}

void UnderwaterPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	WaterParams params;
	if (!mPipeline || !waterParams(renderDataHandle, params)) {
		return;
	}
	const float* eye = params.sky.cameraPos;
	if (eye[1] >= params.surface[1] || std::fabs(eye[0] - params.surface[0]) >= params.surface[3]
		|| std::fabs(eye[2] - params.surface[2]) >= params.surface[3]) {
		return;
	}
	const auto finalFbo = renderDataHandle.frame.framebuffer(FrameId::Final);
	const auto fbo = mTargets.get(renderDataHandle, mPass);
	const auto sceneDepth = renderDataHandle.frame.texture(FrameId::SceneDepth);
	if (!finalFbo || !fbo || !sceneDepth) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	const DescriptorSetHandle set = mSets[rhi->frameInFlight() % mSets.size()];
	const auto block = rhi->allocTransient(params);
	const auto skyLut = Render::Atmosphere::skyTexture();
	rhi->updateDescriptorSets({
		{ .set = set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
		{ .set = set, .binding = 6, .images{ { mSceneCopy, mLinear } } },
		{ .set = set, .binding = 7, .images{ { sceneDepth, mNearest } } },
		{ .set = set, .binding = 15, .buffers{ { block.buffer, 0, sizeof(params) } } },
		{ .set = set, .binding = 20, .images{ { skyLut.texture, skyLut.sampler } } },
	});
	rhi->cmdBlit(cmd, finalFbo, mSceneCopyFbo, BlitMask::Color, BlitFilter::Nearest);

	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = mPass;
	begin.framebuffer = fbo;
	begin.width = static_cast<uint32_t>(screen.renderW);
	begin.height = static_cast<uint32_t>(screen.renderH);
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mPipeline);
	rhi->cmdBindDescriptorSets(cmd, mPipeline, 0, &set, 1, &block.offset, 1);
	UserFrameSet::instance().bind(cmd, mPipeline);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}
