#include "CascadedShadowPass.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <iostream>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <typeinfo>
#include <unordered_set>
#include <vector>

#include "imgui.h"
#include "componentsModule/FrustumComponent.h"
#include "componentsModule/ModelComponent.h"
#include "core/Clocks.h"
#include "core/Engine.h"
#include "core/LoadTrace.h"
#include "core/Params.h"
#include "renderModule/Limbs.h"
#include "renderModule/RenderParts.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "systemsModule/systems/RenderSystem.h"
#include "assetsModule/modelModule/BoundingVolume.h"
#include "systemsModule/systems/CameraSystem.h"

#include <thread>

#include "renderModule/MaterialTextures.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/CascadeShadowComponent.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/IsDrawableComponent.h"
#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "debugModule/Benchmark.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"
#include "renderModule/renderPasses/SunShadowPass.h"
#include "mathModule/Angles.h"
#include "mathModule/Forward.h"
#include "propertiesModule/PropertiesSystem.h"
#include "propertiesModule/SceneEvents.h"
#include "systemsModule/SystemManager.h"
#include "logsModule/logger.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
#include "../../../bin/shaders/sfe_cascade_push.glsl"
}
using SFE::Render::SfeCascadePush;

namespace {
	// How far the middle of a cascade's slice goes across the light from the middle of its map, as a share of the map's half
	// width, before it is drawn anew whatever the refresh rate: a teleport, a fall, a quick turn of the view. The map is
	// wider than its slice by this much (CascadeShadowComponent), so until then the kept map holds the whole of the slice.
	constexpr float kGoneShare = 0.13f;
	// And how far the light turns from the one it was drawn by, as the cosine of the angle (a degree): the moon become the
	// key light after the sun, the hour set. The sun's own way across the sky never goes that far between two frames of it.
	constexpr float kSameLight = 0.99985f;
	// The refresh rate's share of each far cascade from the first on (chooseDrawn): each costs about as much to draw as a
	// near one, and what moves past 12 m moves little on the screen.
	constexpr float kShare[] = { 0.5f, 1.f / 3.f };
	// Far cascades' draws saved up for one frame at most (chooseDrawn).
	constexpr float kMostBanked = 2.f;
	// Each cascade's span of the GPU's time, named (RenderHardwareInterface::cmdGpuMark): the pass's parts in a profile.
	const char* const kCascadeMarks[] = { "cascade 0", "cascade 1", "cascade 2", "cascade 3", "cascade 4", "cascade 5",
		"cascade 6", "cascade 7" };
	// Whether a cascade drawn every frame takes casters only where their shadow can fall in the view: the scene's by the
	// view's frustum swept up-light, faces and grazed edges (GpuScene::cullShadowCasters), and those a pass draws of its
	// own as it judges by ShadowCascade::forThisView (grass by where its shadow ends on the ground).
	bool& onlyTheView() {
		static bool& only = SFE::Params::value("Shadows", "only the view", true, { .help = "Each cascade drawn every frame "
			"takes casters only where their shadow can fall in the view (the scene's by the view swept up-light; a pass's "
			"own as it judges, ShadowCascade::forThisView). Off: by the view's faces alone, as it was (to compare)." });
		return only;
	}
	// The stages a displaced relief's casters' push block is declared for: the cascade's layer read where its matrix is
	// applied, the evaluation, and the leaves' light in the fragment.
	const auto kReliefPushStages = SFE::Render::ShaderStage::Vertex | SFE::Render::ShaderStage::TessEval
		| SFE::Render::ShaderStage::Fragment;
	// Texels a metre a cascade has at least for a caster's detail to read in its shadow -- a leaf card's cut-out outline,
	// the finer of its levels of detail: a centimetre a texel, the cascades about the eye and hands.
	constexpr float kFineTexelsPerMetre = 100.f;
	// Texels a metre a cascade has at least for a leaf card to be cut out by its own outline in it; in one coarser it is
	// drawn solid, its coverage only. Held to the fine cascades (a centimetre a texel), the one past the circle round the
	// body drew a tree's cards there as the rectangles they are, a card thirty centimetres across twenty texels of it.
	float& cutoutTexelsPerMetre() {
		static float& texels = SFE::Params::value("Shadows", "cut-out texels", 20.f, { .help = "Texels a metre a shadow "
			"cascade has at least for a leaf card to be cut out by its outline in it; past it the card is drawn solid, a "
			"rectangle (cheaper, for far cascades where a card is a texel or two).", .min = 0.f, .max = 100.f });
		return texels;
	}

	float intensityAsked() {
		static float& intensity = SFE::Params::value("Shadows", "intensity", 1.f, { .help = "How dark the sun's "
			"shadow is: 1 all of the sun shut out, 0 none cast, and nothing drawn for one.", .min = 0.f, .max = 1.f });
		return std::clamp(intensity, 0.f, 1.f);
	}

	int mapSizeAsked() {
		static int& size = SFE::Params::value("Shadows", "map size", 2048, { .help = "Texels a side of each cascade's "
			"map.", .min = 256.f, .max = 8192.f });
		return std::clamp(size, 256, 8192);
	}

	// The cascades as the numbers have them (group Shadows), read as the sun is made: how many, how far each reaches from
	// the eye, the soft edge's samples in each, and the map they share. The first starts at the camera's near plane and the
	// last ends at its far one at most (CascadeShadowComponent::updateCascades).
	void cascadesFromNumbers(CascadeShadowComponent& shadows) {
		constexpr size_t kMost = SFE::Render::CsmFrame::kMaxCascades;
		static const char* const kReach[kMost] = { "cascade 1 reach", "cascade 2 reach", "cascade 3 reach", "cascade 4 reach",
			"cascade 5 reach", "cascade 6 reach" };
		static const char* const kSamples[kMost] = { "cascade 1 samples", "cascade 2 samples", "cascade 3 samples",
			"cascade 4 samples", "cascade 5 samples", "cascade 6 samples" };
		constexpr float kReachDefault[kMost] = { 4.f, 12.f, 40.f, 400.f, 800.f, 1600.f };
		constexpr int kSamplesDefault[kMost] = { 12, 10, 8, 6, 6, 6 };
		const int count = SFE::Params::value("Shadows", "cascades", 4, { .help = "How many cascades the sun's shadow "
			"map is cut into, nearest first (read as the sun is made).", .min = 1.f, .max = static_cast<float>(kMost) });
		const float bias = SFE::Params::value("Shadows", "cascade bias", 1.f, { .help = "Texels of its own cascade a "
			"surface is pushed toward the sun before it is tested, against acne (more on grazing surfaces).", .min = 0.f,
			.max = 8.f });
		const float margin = SFE::Params::value("Shadows", "cascade depth margin", 1.5f, { .help = "How much deeper than "
			"the slice it covers each cascade's map reaches, toward the sun and away: casters out of the view still "
			"shadow it.", .min = 1.f, .max = 4.f });
		const int mapSize = mapSizeAsked();
		shadows.shadowIntensity = intensityAsked();
		shadows.resolution = { static_cast<float>(mapSize), static_cast<float>(mapSize) };
		const size_t cascades = static_cast<size_t>((std::clamp)(count, 1, static_cast<int>(kMost)));
		shadows.shadowCascadeLevels.assign(1, 0.1f);
		shadows.cascades.assign(cascades, {});
		for (size_t i = 0; i < cascades; ++i) {
			shadows.shadowCascadeLevels.push_back(SFE::Params::value("Shadows", kReach[i], kReachDefault[i], { .help =
				"Metres from the eye this cascade reaches (the last one: how far the sun's shadows go, held to the "
				"camera's far plane).", .min = 0.1f, .max = 5000.f }));
			auto& cascade = shadows.cascades[i];
			cascade.samples = SFE::Params::value("Shadows", kSamples[i], kSamplesDefault[i], { .help = "Samples this "
				"cascade's soft edge takes.", .min = 1.f, .max = 64.f });
			cascade.bias = bias;
			cascade.zMult = { margin, margin };
		}
	}

	// A span of cascade `layer`'s time named for what was drawn in it (`what`: a kind of the scene's casters, or a pass's
	// class), its text kept for as long as the profiler may show it.
	const char* partMark(const size_t layer, const std::string_view what) {
		std::string label = std::string(kCascadeMarks[(std::min)(layer, std::size(kCascadeMarks) - 1)]) + " " + std::string(what);
		static std::mutex mutex;
		static auto* kept = new std::unordered_set<std::string>; // a node each: the text stays where it is
		std::lock_guard lock(mutex);
		return kept->insert(std::move(label)).first->c_str();
	}

	// The sun turned, and its matrix made at once: the cascades are fitted to it in the same frame, and left to
	// TransformSystem's worker the fit would read whichever matrix the worker had got to by then. What places an entity
	// and reads its matrix in one frame reloads it itself (CameraSystem::placeCamera); the worker then finds it clean.
	void placeSun(SFE::ComponentsModule::TransformComponent& sun, const SFE::Math::Vec3& rotation) {
		sun.setRotate(rotation);
		sun.reloadTransform();
	}
}

bool CascadedShadowPass::followKeyLight(const std::vector<Render::DirectionalLight>& lights) {
	const auto key = std::find_if(lights.begin(), lights.end(), [](const auto& light) { return light.castsShadows; });
	if (key == lights.end()) {
		mKeyRadiance = {};
		mKeyShadowStrength = 0.f;
		mData.lightColor = {};
		mData.shadowsIntensity = 0.f;
		return false;
	}
	if (key->rotation != mSunRotation) {
		mSunRotation = key->rotation;
		if (auto transform = ECSHandler::registry().pinComponent<TransformComponent>(mShadowSource)) {
			placeSun(*transform, key->rotation);
		}
	}
	mKeyRadiance = key->radiance;
	mKeyShadowStrength = key->shadowStrength;
	return true;
}

CascadedShadowPass::CascadedShadowPass() {
}

CascadedShadowPass::~CascadedShadowPass() {

}

namespace {
	// ~6x8 UV sphere for glass shadow casters (render sphere is 32x48). Made once and kept to the process's end, as a
	// model's meshes are: the mesh registry holds every mesh it has placed for good, so one a pass held and let go of with
	// itself was left behind as the pass was made again, still named there.
	SFE::Mesh3D* glassShadowMesh() {
		static SFE::Mesh3D* const mesh = [] {
			auto* made = new SFE::Mesh3D;
			constexpr int stacks = 6;
			constexpr int slices = 8;
			auto& verts = made->vertices.edit();
			auto& inds = made->indices;
			verts.push_back({});
			verts.back().position = { 0.f, 1.f, 0.f };
			verts.back().normal = verts.back().position;
			for (int i = 1; i < stacks; ++i) {
				const float v = static_cast<float>(i) / static_cast<float>(stacks);
				const float phi = v * SFE::Math::kPi;
				const float sp = std::sin(phi);
				const float cp = std::cos(phi);
				for (int j = 0; j <= slices; ++j) {
					const float u = static_cast<float>(j) / static_cast<float>(slices);
					const float theta = u * 2.f * SFE::Math::kPi;
					SFE::Vertex3D vert{};
					vert.position = { sp * std::cos(theta), cp, sp * std::sin(theta) };
					vert.normal = vert.position;
					verts.push_back(vert);
				}
			}
			verts.push_back({});
			verts.back().position = { 0.f, -1.f, 0.f };
			verts.back().normal = verts.back().position;
			const unsigned south = static_cast<unsigned>(verts.size() - 1);
			for (int j = 0; j < slices; ++j) {
				inds.push_back(0);
				inds.push_back(1 + j);
				inds.push_back(1 + j + 1);
			}
			for (int i = 0; i < stacks - 2; ++i) {
				const int row = 1 + i * (slices + 1);
				const int next = row + (slices + 1);
				for (int j = 0; j < slices; ++j) {
					inds.push_back(row + j);
					inds.push_back(next + j);
					inds.push_back(row + j + 1);
					inds.push_back(row + j + 1);
					inds.push_back(next + j);
					inds.push_back(next + j + 1);
				}
			}
			const int lastRow = 1 + (stacks - 2) * (slices + 1);
			for (int j = 0; j < slices; ++j) {
				inds.push_back(lastRow + j);
				inds.push_back(south);
				inds.push_back(lastRow + j + 1);
			}
			return made;
		}();
		return mesh;
	}
}

void CascadedShadowPass::init(SystemsModule::RenderData& renderDataHandle) {
	if (mInited) {
		return;
	}
	mInited = true;

	// The cascades' frame is the world's, not the pass's: one made by a pass before this one (the pass made again with the
	// device, or turned off and on) is taken. It holds the cascades' settings and is turned as the key light is (gather);
	// the light itself is the scene's (Render::DirectionalLight).
	mShadowSource = ecss::INVALID_ID;
	for (const auto& [id, debug, shadows] : ECSHandler::registry().view<const DebugDataComponent, const CascadeShadowComponent>()) {
		if (debug && shadows && debug->stringId == "cascadeShadows") {
			mShadowSource = id;
			break;
		}
	}
	if (mShadowSource == ecss::INVALID_ID) {
		mShadowSource = ECSHandler::registry().takeEntity();
		ECSHandler::registry().addComponent<TransformComponent>(mShadowSource, mShadowSource);
		auto cmp = ECSHandler::registry().addComponent<CascadeShadowComponent>(mShadowSource, mShadowSource);
		auto debugData = ECSHandler::registry().addComponent<DebugDataComponent>(mShadowSource);
		debugData->stringId = "cascadeShadows";
		cascadesFromNumbers(*cmp);
	}
	// What it was made by: a number set after this and before the first frame is a change as any later one.
	mMapSizeAsked = mapSizeAsked();
	// Turned to the key light there and then, so the first frame's cascades are cast from it.
	followKeyLight(renderDataHandle.directional);
	// And to the key light of each scene loaded after, when it is told of (SceneEvents.h).
	PropertiesModule::onSceneLoaded(this, [this](const PropertiesModule::SceneLoaded&) {
		auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		followKeyLight(Render::gatherDirectionalLights(render ? render->getRenderData().graphics.sunIntensity : 1.f));
	});

	initRender(renderDataHandle.scene);
	renderDataHandle.frame.setData(FrameId::Csm, &mData);
	renderDataHandle.frame.set(FrameId::ShadowCsm, { .texture = lightDepthMa, .sampler = lightSampler });
	renderDataHandle.frame.set(FrameId::ShadowCsmDepth, { .texture = lightDepthMa, .sampler = lightDepthSampler });
}

void CascadedShadowPass::makeMaps(const int size, const uint32_t layers) {
	auto* rhi = Engine::instance()->rhi();
	mMapSize = size;
	TextureDesc depthTex;
	depthTex.width = size;
	depthTex.height = size;
	depthTex.depth = layers;
	depthTex.arrayLayers = layers;
	depthTex.dimension = TextureDimension::Array;
	depthTex.format = TextureFormat::DEPTH_COMPONENT32;
	depthTex.usage = TextureUsage::DepthStencilAttachment | TextureUsage::Sampled;
	depthTex.debugName = "Sun shadow cascades";
	depthTex.always = "the shadows of the sun, read every frame";
	lightDepthMa = own(rhi->createTexture(depthTex));

	// One framebuffer per layer, not one layered framebuffer: with the geometry shader gone the
	// layer comes from the attachment, and every cascade is its own render pass anyway now that
	// each draws its own culled list.
	lightFbos.clear();
	for (uint32_t layer = 0; layer < layers; ++layer) {
		FramebufferDesc fb{};
		fb.width = static_cast<uint32_t>(size);
		fb.height = static_cast<uint32_t>(size);
		fb.renderPass = renderPass;
		fb.layers = 1;
		FramebufferAttachmentDesc depthAtt;
		depthAtt.texture = lightDepthMa;
		depthAtt.mipLevel = 0;
		depthAtt.layer = layer;
		fb.depthStencilAttachment = depthAtt;
		lightFbos.push_back(own(rhi->createFramebuffer(fb)));
	}
	// Nothing is in them yet: every cascade drawn anew.
	for (auto& cascade : mCascades) {
		cascade.drawn = false;
	}
}

void CascadedShadowPass::initRender(GpuScene* scene) {
	auto cmp = ECSHandler::registry().pinComponent<CascadeShadowComponent>(mShadowSource);
	auto& cameraProjection = ECSHandler::registry().pinComponent<const CameraComponent>(ECSHandler::getSystem<SFE::SystemsModule::CameraSystem>()->getCurrentCamera())->getProjection();

	cmp->updateCascades(cameraProjection);

	mGlassShadowMeshData = SFE::MeshVaoRegistry::instance()->get(glassShadowMesh());

	const uint32_t cascadeLayers = static_cast<uint32_t>((std::max)(size_t{1}, cmp->cascades.size()));

	SamplerDesc shadowSamp;
	shadowSamp.minFilter = FilterMode::Linear;
	shadowSamp.magFilter = FilterMode::Linear;
	shadowSamp.addressU = AddressMode::ClampToEdge;
	shadowSamp.addressV = AddressMode::ClampToEdge;
	shadowSamp.addressW = AddressMode::ClampToEdge;
	shadowSamp.compareOp = CompareOp::LessEqual;

	SamplerDesc depthSamp;
	depthSamp.minFilter = FilterMode::Nearest;
	depthSamp.magFilter = FilterMode::Nearest;
	depthSamp.addressU = AddressMode::ClampToEdge;
	depthSamp.addressV = AddressMode::ClampToEdge;
	depthSamp.addressW = AddressMode::ClampToEdge;
	depthSamp.compareOp = CompareOp::None;

	lightSampler = own(Engine::instance()->rhi()->createSampler(shadowSamp));
	lightDepthSampler = own(Engine::instance()->rhi()->createSampler(depthSamp));

	auto* rhi = Engine::instance()->rhi();

	RenderPassDesc rpDesc;
	rpDesc.hasDepthStencil = true;
	rpDesc.depthAttachment.loadOp = AttachmentLoadOp::Clear;
	rpDesc.depthAttachment.storeOp = AttachmentStoreOp::Store;
	rpDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
	renderPass = own(rhi->createRenderPass(rpDesc));
	rpDesc.depthAttachment.loadOp = AttachmentLoadOp::Load;
	loadRenderPass = own(rhi->createRenderPass(rpDesc));

	makeMaps(static_cast<int>(cmp->resolution.x), cascadeLayers);

	// Set 0: buffers, one per cascade. Set 1: the caster's mask texture, shared. A displaced relief's casters read the
	// cascade's matrix, the materials and the camera in their tessellation (cascadeShadowMap_relief.*).
	const auto kTessellation = Render::ShaderStage::TessControl | Render::ShaderStage::TessEval;
	Render::DescriptorSetLayoutDesc bufferLayoutDesc;
	bufferLayoutDesc.bindings.emplace_back(11, Render::DescriptorType::UniformBufferDynamic, Render::ShaderStage::Vertex | Render::ShaderStage::TessEval);
	bufferLayoutDesc.bindings.emplace_back(1, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(2, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(3, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	bufferLayoutDesc.bindings.emplace_back(7, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment | kTessellation);
	// The wind, for casters that sway in it; the camera, for a relief's tessellation.
	bufferLayoutDesc.bindings.emplace_back(5, Render::DescriptorType::UniformBuffer, Render::ShaderStage::Vertex | kTessellation);
	// cascadeShadowMap_csm.vs reads a plant's limbs (Limbs).
	bufferLayoutDesc.bindings.emplace_back(38, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex);
	// A clustered caster's vertices, pulled (MeshVaoRegistry::bindPull).
	MeshVaoRegistry::addPullBindings(bufferLayoutDesc);
	mBufferLayout = own(rhi->createDescriptorSetLayout(bufferLayoutDesc));

	Render::DescriptorSetLayoutDesc textureLayoutDesc;
	textureLayoutDesc.bindings.emplace_back(4, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	mTextureLayout = own(rhi->createDescriptorSetLayout(textureLayoutDesc));

	GraphicsPipelineDesc pipelineDesc;
	pipelineDesc.depthStencilState.depthTest = true;
	pipelineDesc.depthStencilState.depthWrite = true;
	pipelineDesc.depthStencilState.depthCompareOp = CompareOp::Less;
	pipelineDesc.cullMode = CullMode::Front;
	// Pushed off the sun by their slope (GraphicsSettings::shadowSlopeBias), set as each is bound.
	pipelineDesc.depthBias = true;
	// Plain CCW, like every other pass. toVkFrontFace already inverts the winding to absorb the
	// un-flipped Vulkan viewport, so branching on the backend here compensated a second time and
	// left the two backends storing opposite faces: OpenGL the far surface, Vulkan the near one.
	pipelineDesc.frontFace = FrontFace::CounterClockWise;
	pipelineDesc.renderPass = renderPass;
	pipelineDesc.descriptorSetLayouts = { mBufferLayout, mTextureLayout };
	// Set 3, the application's frame data (UserFrameSet), for what its dissolve hook (sfe_user_dissolve.glsl, in
	// cascadeShadowMap.fs) reads of its own; the three pipelines below are made from this desc.
	UserFrameSet::instance().extend(pipelineDesc);
	pipelineDesc.pushConstantSize = sizeof(SfeCascadePush);
	// The vertex shader applies the cascade matrix now, so it needs the push block too.
	pipelineDesc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
	// Every pipeline below made for each kind of vertex (GpuScene::VertexKind): the casters that hang from no bone, the skin's
	// code left out (GpuScene::vertexVariant), those that do, and those drawn by their clusters, their vertices pulled and
	// none of the streams' input (GpuScene::vertexLayout). The first `kinds` of them.
	using Kinds = std::array<ShaderModuleHandle, GpuScene::kVertexKinds>;
	const auto vertices = [&](const char* shader, const size_t kinds) {
		Kinds out{};
		for (size_t kind = 0; kind < kinds; ++kind) {
			out[kind] = keep(mShaders, rhi->loadShader(ShaderStage::Vertex, GpuScene::vertexVariant(shader, static_cast<GpuScene::VertexKind>(kind))));
		}
		return out;
	};
	const Kinds vertex = vertices("shaders/cascadeShadowMap_csm.vs", GpuScene::kVertexKinds);
	const auto make = [&](Held<PipelineHandle> (&made)[GpuScene::kVertexKinds], const Kinds& shaders) {
		for (size_t kind = 0; kind < GpuScene::kVertexKinds; ++kind) {
			if (shaders[kind]) {
				pipelineDesc.shaders.vertex = shaders[kind];
				pipelineDesc.layout = GpuScene::vertexLayout(static_cast<GpuScene::VertexKind>(kind));
				made[kind] = own(rhi->createGraphicsPipeline(pipelineDesc));
			}
		}
	};

	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap_opaque.fs"));
	make(pipelineOpaque, vertex);

	// Cut-out casters are cards more often than not -- leaves, grass -- one polygon thick: culling either side leaves
	// half of them out of the shadow, depending on which way each faces the sun.
	pipelineDesc.cullMode = CullMode::None;
	// Its own shader for the holes a tree's or a plant's leaves let the sun through (thinLight), the same as the cut-out's.
	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap_solid.fs"));
	make(pipelineCutoutSolid, vertex);

	pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap.fs"));
	make(pipelineCutout, vertex);

	// A displaced relief's casters (GpuScene::DrawGroup::tessellated): the three again, each triangle cut and moved by its
	// heights as the surface's own is, then put into the cascade (cascadeShadowMap_relief.*). Set 1 holds its heights
	// at 6 beside the mask. Without them (no tessellation on the device), drawn as any caster, the relief's mid.
	Render::DescriptorSetLayoutDesc reliefTextureLayoutDesc;
	reliefTextureLayoutDesc.bindings.emplace_back(4, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Fragment);
	reliefTextureLayoutDesc.bindings.emplace_back(6, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::TessEval);
	mReliefTextureLayout = own(rhi->createDescriptorSetLayout(reliefTextureLayoutDesc));
	const Kinds reliefVertex = vertices("shaders/cascadeShadowMap_relief.vs", 2);
	const auto reliefControl = keep(mShaders, rhi->loadShader(ShaderStage::TessControl, "shaders/cascadeShadowMap_relief.tesc"));
	const auto reliefEvaluation = keep(mShaders, rhi->loadShader(ShaderStage::TessEval, "shaders/cascadeShadowMap_relief.tese"));
	if (reliefVertex[0] && reliefVertex[1] && reliefControl && reliefEvaluation) {
		pipelineDesc.descriptorSetLayouts[1] = mReliefTextureLayout;
		pipelineDesc.shaders.tessControl = reliefControl;
		pipelineDesc.shaders.tessEval = reliefEvaluation;
		pipelineDesc.patchControlPoints = 3;
		// The cascade's layer is the evaluation's now, where the cascade's matrix is applied.
		pipelineDesc.pushConstantStages = kReliefPushStages;
		make(pipelineCutoutRelief, reliefVertex);
		pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap_solid.fs"));
		make(pipelineCutoutSolidRelief, reliefVertex);
		pipelineDesc.cullMode = CullMode::Front;
		pipelineDesc.shaders.fragment = keep(mShaders, rhi->loadShader(ShaderStage::Fragment, "shaders/cascadeShadowMap_opaque.fs"));
		make(pipelineOpaqueRelief, reliefVertex);
	}
	else {
		LogsModule::Logger::LOG_WARNING("CascadedShadowPass: a displaced relief's shadow shaders missing; its casters are drawn untessellated");
	}
	// Its push block in both stages, as the casters' (sfe_cascade_push.glsl).
	pipelineDesc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
	if (scene) {
		pipelineVoxels = own(scene->voxelPipeline(pipelineDesc, mBufferLayout, "SFE_VOXEL_CASCADE"));
		pipelineImpostors = own(scene->impostorPipeline(pipelineDesc, mBufferLayout, "SFE_IMPOSTOR_CASCADE"));
	}
}

SFE::Render::DescriptorSetHandle CascadedShadowPass::reliefSet(TextureHandle mask, TextureHandle heights) {
	auto* rhi = Engine::instance()->rhi();
	if (mask && rhi->getNativeTextureId(mask) == 0) {
		mask = {};
	}
	if (heights && rhi->getNativeTextureId(heights) == 0) {
		heights = {};
	}
	auto& set = mReliefSets[(static_cast<uint64_t>(mask.id) << 32) | heights.id];
	if (!set) {
		const auto* white = SFE::Render::whiteTexel();
		set = own(rhi->allocateDescriptorSet(mReliefTextureLayout));
		rhi->updateDescriptorSets({
			{ .set = set, .binding = 4, .images{ { mask ? mask : white->texture, white->sampler } } },
			{ .set = set, .binding = 6, .images{ { heights ? heights : defaultHeightTexture(), white->sampler } } },
		});
	}
	return set;
}

size_t CascadedShadowPass::nearCascades(const std::vector<float>& levels) {
	size_t near = 0;
	while (near + 1 < levels.size() && levels[near] < kNearReach) {
		++near;
	}
	return near;
}

size_t CascadedShadowPass::firstWhole(const std::vector<ComponentsModule::ShadowCascade>& cascades, const size_t firstFar,
	const float leastTexels, const float sunWidth, const float widest) {
	size_t whole = 0;
	while (whole + 1 < (std::min)(cascades.size(), firstFar) && cascades[whole].nearPad * sunWidth >= widest
		&& leastTexels * cascades[whole + 1].worldPerTexel <= widest) {
		++whole;
	}
	return whole;
}

bool CascadedShadowPass::mapStands(const Math::Mat4& kept, const Math::Mat4& now) {
	const auto row = [](const Math::Mat4& m, const int i) { return Math::Vec3{ m[0][i], m[1][i], m[2][i] }; };
	const auto keptDepth = row(kept, 2);
	const auto nowDepth = row(now, 2);
	if (Math::dot(keptDepth, nowDepth) < kSameLight * Math::length(keptDepth) * Math::length(nowDepth)) {
		return false;
	}
	// The light the same, the two maps' axes are: how far apart their middles are along each, in half widths of the kept.
	const auto apart = [&](const int i) {
		return now[3][i] / (std::max)(Math::length(row(now, i)), 1e-12f) * Math::length(row(kept, i)) - kept[3][i];
	};
	const float x = apart(0);
	const float y = apart(1);
	return x * x + y * y <= kGoneShare * kGoneShare;
}

std::vector<bool> CascadedShadowPass::chooseDrawn(const std::vector<Timing>& cascades, const size_t firstFar,
	const float rate, const float step, float& budget) {
	constexpr float kMust = std::numeric_limits<float>::max();
	std::vector<std::pair<float, size_t>> due; // how overdue each is, and which
	float shares = 0.f;
	for (size_t layer = 0; layer < cascades.size(); ++layer) {
		const bool everyFrame = layer < firstFar;
		const float share = everyFrame ? 1.f : kShare[(std::min)(layer - firstFar, std::size(kShare) - 1)];
		shares += everyFrame ? 0.f : share;
		if (everyFrame || cascades[layer].must) {
			due.emplace_back(kMust, layer);
		}
		else if (rate <= 0.f || cascades[layer].age * rate * share >= 1.f) {
			due.emplace_back(cascades[layer].age * rate * share, layer);
		}
	}
	size_t perFrame = cascades.size();
	if (rate > 0.f) {
		const float earned = shares * rate * step;
		budget = (std::min)(budget + earned, (std::max)(earned, kMostBanked));
		perFrame = static_cast<size_t>((std::max)(budget, 0.f));
	}
	std::stable_sort(due.begin(), due.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
	// The budget is the far ones' turns alone. Counted by place in the list, the near ones -- first in it, drawn every
	// frame -- took the turns: with four of them and two turns at most, no far cascade came by its rate, only once the
	// camera had gone a quarter of its width (36 m for one 96 m out, 150 m for one 400 m out). A player standing still
	// kept the far shadows of where the sun had been, and of what had moved since; the further the cascade the older.
	std::vector<bool> drawn(cascades.size(), false);
	size_t turns = 0;
	float drawnNow = 0.f;
	for (const auto& [overdue, layer] : due) {
		drawn[layer] = overdue == kMust || turns++ < perFrame;
		drawnNow += drawn[layer] && layer >= firstFar ? 1.f : 0.f;
	}
	// One drawn at once over the budget is paid back over the next frames, no more than one cascade's worth; the near
	// ones are outside the budget.
	budget = (std::max)(budget - drawnNow, -1.f);
	return drawn;
}

void CascadedShadowPass::gather(SystemsModule::RenderData& renderDataHandle) {
	mGathered = false;
	if (!mInited) {
		return;
	}
	debug(renderDataHandle);

	// Cast from the key light, whichever it is now: a sun by day, a moon by night. With none, no shadow: the frame still
	// reads this pass's cascades (lit by nought), not what another made of them before.
	if (!followKeyLight(renderDataHandle.directional)) {
		renderDataHandle.frame.setData(FrameId::Csm, &mData);
		renderDataHandle.frame.set(FrameId::ShadowCsm, { .texture = lightDepthMa, .sampler = lightSampler });
		return;
	}

	auto shadowsComp = ECSHandler::registry().pinComponent<CascadeShadowComponent>(mShadowSource);
	if (!shadowsComp) {
		return;
	}

	// The size changed since: the cascades fitted to its texels, the maps made anew as they are drawn (render).
	if (const int asked = mapSizeAsked(); asked != mMapSizeAsked) {
		shadowsComp->resolution = { static_cast<float>(asked), static_cast<float>(asked) };
		mMapSizeAsked = asked;
	}
	// None to be seen: the light as it is, and no maps drawn or looked up in (SunShadowPass then clears to lit).
	shadowsComp->shadowIntensity = intensityAsked();
	if (shadowsComp->shadowIntensity <= 0.f) {
		updateRenderData(renderDataHandle);
		renderDataHandle.frame.set(FrameId::ShadowCsmDepth, {});
		return;
	}
	shadowsComp->calculateLightSpaceMatrices(renderDataHandle.cameraProjection, renderDataHandle.current.view, renderDataHandle.shadowFocus);
	const auto lightMatrices = shadowsComp->getLightSpaceMatrices();

	updateRenderData(renderDataHandle);

	if (!lightMatrices.empty()) {
		mData.lightSpaceMatrices = lightMatrices;
	}
	mCascadesNow = shadowsComp->cascades;
	mGathered = true;
}

void CascadedShadowPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	if (!mInited) {
		return;
	}
	// Whether they are drawn or not: small ones asked for are small in memory with no shadow cast too.
	if (const int size = static_cast<int>(mData.resolution.x); size > 0 && size != mMapSize) {
		makeMaps(size, static_cast<uint32_t>(lightFbos.size()));
		mData.shadowMapTexture = lightDepthMa;
		renderDataHandle.frame.set(FrameId::ShadowCsm, { .texture = lightDepthMa, .sampler = lightSampler });
		if (mGathered) {
			renderDataHandle.frame.set(FrameId::ShadowCsmDepth, { .texture = lightDepthMa, .sampler = lightDepthSampler });
		}
	}
	if (!mGathered) {
		return;
	}

	FUNCTION_BENCHMARK;

	auto rhi = Engine::instance()->rhi();
	// The near ones (holding any of the first kNearReach metres, nearCascades) are drawn every frame: a controlled
	// character's own shadow and the leaves swaying over the ground about it, kept a frame or two, trailed the running
	// feet and stepped while the leaves moved smoothly. However many there are: one fitted round the hands alone, for
	// their own shadows, is near as well.
	// A far one is drawn no more often than graphics.shadowRefreshRate times a second (0: every frame), and what moves in
	// it moves in its shadow that much later; kShare of that, from the first far one on, a half and a third: each costs
	// about as much to draw as a near one, and what moves past 12 m moves little on the screen. At that rate whether its
	// volume moved or not: kept while it stood still (camera and sun put, the circle round its slice snapped to texels),
	// a standing player's far cascades came anew every 30 frames only, and what moved in them -- trees swaying 24 m off,
	// a car, the grass about the view -- left its old shadow standing that long. One that skips keeps the matrix it was
	// last drawn with, so lighting reads its map where it was drawn. Those due are drawn the most overdue first, and no
	// more of them a frame than keep them all to their rates at the rate the frames come, the fractions carried on
	// rather than rounded up: the cost spread over the frames, no more than kMostBanked saved up for one. One whose slice
	// has gone kGoneShare of its half width from its map, or whose light is another, is drawn at once, whatever the rate
	// (mapStands). Told by how far the camera had gone alone, one kept through a turn of the view had none of the shadows
	// the view had turned to -- its slice lies all ahead of the eye --, and as the moon came after the sun the far
	// shadows lay the old light's way.
	const size_t firstFar = nearCascades(mData.shadowCascadeLevels);
	// Those that hold only what stands near them (firstWhole), by the sun's shadow's least filter (SunShadowPass), the
	// widest penumbra and the sun's width.
	mData.firstWhole = static_cast<uint32_t>(firstWhole(mData.shadowCascades, firstFar, SunShadowPass::settings.leastTexels,
		renderDataHandle.graphics.shadowSunWidth, renderDataHandle.graphics.shadowPenumbraMost));
	mCascades.resize(lightFbos.size());
	const size_t count = (std::min)({ mCascades.size(), mData.lightSpaceMatrices.size(), mData.shadowCascades.size() });
	std::vector<Timing> timing(count);
	for (size_t layer = 0; layer < count; ++layer) {
		auto& cascade = mCascades[layer];
		// The pictures start again (a hold of the animation clock): every cascade drawn anew, at the held time.
		if (SFE::Clocks::restarting()) {
			cascade.drawn = false;
		}
		cascade.age += Engine::instance()->getDeltaTime();
		timing[layer].must = !cascade.drawn || !mapStands(cascade.lightSpace, mData.lightSpaceMatrices[layer]);
		timing[layer].age = cascade.age;
	}
	const auto drawn = chooseDrawn(timing, firstFar, renderDataHandle.graphics.shadowRefreshRate,
		Engine::instance()->getDeltaTime(), mDrawBudget);
	// Past `count` there is no matrix to keep from before: those are not skipped.
	std::vector<bool> skip(mCascades.size(), false);
	for (size_t layer = 0; layer < count; ++layer) {
		skip[layer] = !drawn[layer];
	}
	for (size_t layer = 0; layer < count; ++layer) {
		auto& cascade = mCascades[layer];
		if (skip[layer]) {
			mData.lightSpaceMatrices[layer] = cascade.lightSpace;
			mData.shadowCascades[layer] = cascade.settings;
		}
		else {
			cascade.lightSpace = mData.lightSpaceMatrices[layer];
			cascade.settings = mData.shadowCascades[layer];
			cascade.drawn = true;
			cascade.age = 0.f;
		}
	}
	const auto matrices = Utils::allocMatrices(mData.lightSpaceMatrices, CsmFrame::kMaxCascades);

	auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
	auto& scene = renderSystem->scene();
	if (!mProxyRegistered) {
		scene.setGlassShadowProxy(mGlassShadowMeshData);
		mProxyRegistered = true;
	}
	const auto materials = renderSystem->materials().upload();
	// Whatever else draws casters of its own -- grass, impostors, a game's own -- says so by implementing
	// ShadowCasterPass; this pass does not know what they are.
	std::vector<ShadowCasterPass*> casters;
	for (const auto& pass : renderSystem->renderPasses()) {
		if (auto* caster = dynamic_cast<ShadowCasterPass*>(pass.get())) {
			caster->prepareShadows(renderDataHandle, cmd);
			casters.push_back(caster);
		}
	}

	// A caster only needs the fragment shader when something can make it transparent: an alpha cutout, a
	// mask or a dithered opacity. Everything else writes depth on a pipeline with no fragment shader work,
	// which keeps early-Z for the bulk of the scene.
	const auto& groups = scene.groups(GpuScene::List::Shadow);

	// Each layer's volume and resolution first, and the casters of every one drawn this frame culled together
	// (GpuScene::cullShadowCasters of several): culled a layer at a time, each waited twice on the GPU emptying.
	std::vector<FrustumModule::Frustum> volumes(lightFbos.size());
	std::vector<float> texels(lightFbos.size(), 0.f);
	std::vector<GpuScene::ShadowCasters> culls;
	for (size_t layer = 0; layer < lightFbos.size(); ++layer) {
		if (!lightFbos[layer]) {
			continue;
		}
		// The cascade's own volume, widened a little so casters just outside it still reach in: casters are culled by
		// their bounds, so a margin is only for those that move past their bounds between the cull and the draw.
		auto& frustum = volumes[layer];
		frustum = layer < mCascadesNow.size() ? mCascadesNow[layer].frustum : FrustumModule::Frustum{};
		for (auto* plane : { &frustum.leftFace, &frustum.rightFace, &frustum.topFace, &frustum.bottomFace, &frustum.nearFace, &frustum.farFace }) {
			plane->distance += 2.f;
		}
		// Towards the sun without a limit that matters: the casters shaders press onto the near plane (pancaking) still
		// have to be drawn, and at a low sun they stand far up-sun of what they shade. Not in one that holds only what
		// stands near it (CsmFrame::firstWhole): no further than its near plane, which clips what stands past it.
		if (layer >= mData.firstWhole) {
			frustum.nearFace.distance += kCasterReachTowardsSun;
		}
		// Texels a metre covers: the light's projection is orthographic, so its x row's length in NDC per metre.
		float& texelsPerMetre = texels[layer];
		if (layer < mData.lightSpaceMatrices.size()) {
			const auto& lightSpace = mData.lightSpaceMatrices[layer];
			texelsPerMetre = Math::length(Math::Vec3{ lightSpace[0][0], lightSpace[1][0], lightSpace[2][0] }) * mData.resolution.x * 0.5f;
		}
		// No occlusion culling: building a depth pyramid of each cascade every frame cost more than the casters it
		// saved. The cascades redrawn every frame also leave out casters whose shadow falls outside the camera's view;
		// a kept map may be read after the camera has turned, so those draw everything in their volume.
		// In a coarse one a caster's own shading is too far off to show the coarser silhouette.
		const bool fine = texelsPerMetre >= kFineTexelsPerMetre;
		mCascades[layer].view.lodBias = fine ? 0u : 1u;
		// Its opaque casters drawn by their back faces alone (CullMode::Front, below): a closed one's clusters wholly facing
		// the sun are left out before they are drawn (GpuScene::ShadowSide).
		if (!skip[layer] && layer < mCascadesNow.size()) {
			culls.push_back({ &mCascades[layer].view, frustum, layer < firstFar ? &renderDataHandle.mCamFrustum : nullptr, texelsPerMetre, true });
		}
	}
	const bool culled = scene.cullShadowCasters(cmd, culls, mData.lightDirection);
	// The cascades drawn this frame, as each caster's pass is given them one by one below, for its own cull of all of
	// them at once before the first render pass.
	{
		std::vector<ShadowCascade> drawnCascades;
		for (size_t layer = 0; layer < lightFbos.size(); ++layer) {
			if (lightFbos[layer] && !skip[layer] && layer < mData.lightSpaceMatrices.size()) {
				drawnCascades.push_back({ renderDataHandle, cmd, mData.lightSpaceMatrices[layer], volumes[layer], mData.lightDirection,
					texels[layer], static_cast<uint32_t>(layer), layer < firstFar && onlyTheView() });
			}
		}
		for (auto* caster : casters) {
			caster->cullShadowCasters(drawnCascades, cmd);
		}
	}

	// Every layer, not just the ones with casters. A cascade that renders no pass keeps last frame's depth
	// and, on Vulkan, never reaches SHADER_READ_ONLY, so sampling it is undefined.
	for (size_t layer = 0; layer < lightFbos.size(); ++layer) {
		if (!lightFbos[layer]) {
			continue;
		}
		auto& cascade = mCascades[layer];
		const auto& frustum = volumes[layer];
		const float texelsPerMetre = texels[layer];
		const bool visible = culled && !skip[layer] && layer < mCascadesNow.size();

		if (visible) {
			if (!cascade.set) {
				cascade.set = own(rhi->allocateDescriptorSet(mBufferLayout));
			}
			if (matrices.buffer.id != cascade.matricesId) {
				cascade.matricesId = matrices.buffer.id;
				rhi->updateDescriptorSets({ { .set = cascade.set, .binding = 11, .buffers{ { matrices.buffer, 0, sizeof(Math::Mat4) * CsmFrame::kMaxCascades } } } });
			}
			const uint32_t ids[5] = { renderDataHandle.transformsSSBO.id, renderDataHandle.bonesSSBO.id, cascade.view.visible.id, materials.id,
				renderDataHandle.cameraMatricesUBO.id };
			if (!std::equal(std::begin(ids), std::end(ids), std::begin(cascade.boundIds))) {
				std::copy(std::begin(ids), std::end(ids), std::begin(cascade.boundIds));
				rhi->updateDescriptorSets({
					{ .set = cascade.set, .binding = 1, .buffers{ { renderDataHandle.transformsSSBO } } },
					{ .set = cascade.set, .binding = 2, .buffers{ { renderDataHandle.bonesSSBO } } },
					{ .set = cascade.set, .binding = 3, .buffers{ { cascade.view.visible } } },
					{ .set = cascade.set, .binding = 7, .buffers{ { materials } } },
					{ .set = cascade.set, .binding = 5, .buffers{ { renderDataHandle.cameraMatricesUBO } } },
				});
			}
			Limbs::instance().bind(*rhi, cascade.set);
			MeshVaoRegistry::instance()->bindPull(*rhi, cascade.set);
		}

		RenderPassBeginInfo begin;
		// A skipped cascade still gets its (empty) pass, keeping last frame's depth.
		begin.renderPass = skip[layer] ? loadRenderPass : renderPass;
		begin.framebuffer = lightFbos[layer];
		begin.x = 0;
		begin.y = 0;
		begin.width = static_cast<int>(mData.resolution.x);
		begin.height = static_cast<int>(mData.resolution.y);
		// Its casters recorded in parts at once (drawCasters).
		begin.parts = visible;
		rhi->cmdBeginRenderPass(cmd, begin);
		const bool marks = rhi->gpuShaderMarks();

		// sfe_cascade_push.glsl's, the casters' and the voxels'.
		SfeCascadePush push{};
		push.cascadeLayer = static_cast<int>(layer);
		push.thinLight = renderDataHandle.graphics.shadowThinLight;
		push.nearOnly = layer < mData.firstWhole ? 1.f : 0.f;
		const float depthBiasMost = layer < mCascadesNow.size()
			? renderDataHandle.graphics.shadowSlopeBiasMost / (std::max)(mCascadesNow[layer].depthRange, 1e-4f) : 0.f;

		const auto drawCasters = [&]() {

			// In a coarse cascade a leaf card's cut-out outline hardly reads in the shadow, only its coverage: drawn solid
			// there, without the texture fetch the cut-out takes (cut out to 50 m the floor of a forest looked much the same,
			// and the pass took 9 ms instead of 4) -- but only where a card is a texel or so (cutoutTexelsPerMetre).
			const bool solidCutouts = texelsPerMetre < cutoutTexelsPerMetre();
			// Each group drawn, in order -- solid casters first, so their depth is there to reject the cut-out ones behind
			// them -- with its pipeline and its mask's set, made here the first time: so the draws can be recorded in parts
			// at once (recordParts), each making nothing.
			struct Step {
				const GpuScene::DrawGroup* group;
				PipelineHandle pipeline;
				DescriptorSetHandle mask;
				bool relief;
			};
			static std::vector<Step> steps;
			steps.clear();
			for (const bool cutoutPass : { false, true })
			for (const auto& group : groups) {
				if (group.batchCount == 0 || (group.cutout && !solidCutouts) != cutoutPass) {
					continue;
				}
				// A displaced relief's on its own pipelines, when the device has them.
				const auto kind = static_cast<size_t>(GpuScene::vertexKind(group));
				const bool relief = group.tessellated && pipelineOpaqueRelief[kind];
				const auto pipeline = relief
					? (!group.cutout ? pipelineOpaqueRelief : solidCutouts ? pipelineCutoutSolidRelief : pipelineCutoutRelief)[kind]
					: (!group.cutout ? pipelineOpaque : solidCutouts ? pipelineCutoutSolid : pipelineCutout)[kind];
				steps.push_back({ &group, pipeline, relief ? reliefSet(group.maskTexture, group.reliefTexture)
					: mMaskSets.get(mTextureLayout, 4, group.maskTexture), relief });
			}
			static int& partDraws = SFE::Params::value("Shadows", "partDraws", 300, { .help = "Draws worth a part of their own as a "
				"cascade's casters are recorded in parts at once (recordParts); fewer, and handing them out costs more than it "
				"gains.", .min = 16.f, .max = 4000.f });
			const uint32_t parts = partsFor(steps.size(), static_cast<size_t>((std::max)(partDraws, 1)));
			const auto kindOf = [&](const Step& step) {
				return step.relief ? (step.group->cutout ? "relief cut-out" : "relief")
					: !step.group->cutout ? "opaque" : solidCutouts ? "cut-out solid" : "cut-out";
			};
			recordParts(cmd, parts, [&](const uint32_t part, const CommandListHandle list) {
				// The mask's set bound last with the pipeline bound now (set 1); the cascade's (0) and the application's
				// (UserFrameSet) go with each pipeline bound, and stay for its groups, whose layouts are the same.
				PipelineHandle bound{};
				DescriptorSetHandle boundMask{};
				const size_t to = steps.size() * (part + 1) / parts;
				for (size_t k = steps.size() * part / parts; k < to; ++k) {
					const auto& [group, pipeline, mask, relief] = steps[k];
					const DescriptorSetHandle sets[] = { cascade.set, mask };
					if (pipeline.id != bound.id) {
						bound = pipeline;
						rhi->cmdBindPipeline(list, pipeline);
						// After the pipeline: OpenGL keeps the vertex and index buffers on the pipeline's VAO.
						scene.bindGeometry(list, cascade.view, *group);
						rhi->cmdPushConstants(list, pipeline, relief ? kReliefPushStages : ShaderStage::Vertex | ShaderStage::Fragment,
							&push, sizeof(push));
						rhi->cmdSetDepthBias(list, 0.f, renderDataHandle.graphics.shadowSlopeBias, depthBiasMost);
						rhi->cmdBindDescriptorSets(list, pipeline, 0, sets, 2, &matrices.offset, 1);
						// The application's frame data, after the pass's own sets (UserFrameSet::bind).
						UserFrameSet::instance().bind(list, pipeline);
						boundMask = mask;
					}
					else if (mask.id != boundMask.id) {
						rhi->cmdBindDescriptorSets(list, pipeline, 1, &sets[1], 1);
						boundMask = mask;
					}
					scene.draw(list, cascade.view, *group);
					// While the profiler takes the GPU's spans by shader (gpuShaderMarks, which records these in one list),
					// each kind of the scene's casters a span of its own.
					if (marks && (k + 1 == to || kindOf(steps[k + 1]) != kindOf(steps[k]))) {
						rhi->cmdGpuMark(list, partMark(layer, kindOf(steps[k])), false);
					}
				}
			});
		};

		if (visible) {
			drawCasters();
			// The scene's voxels the cascade's walk listed, after its casters (on this list: after the parts).
			if (pipelineVoxels) {
				rhi->cmdBindPipeline(cmd, pipelineVoxels);
				rhi->cmdPushConstants(cmd, pipelineVoxels, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
				rhi->cmdSetDepthBias(cmd, 0.f, renderDataHandle.graphics.shadowSlopeBias, depthBiasMost);
				rhi->cmdBindDescriptorSets(cmd, pipelineVoxels, 0, cascade.set.address(), 1, &matrices.offset, 1);
				UserFrameSet::instance().bind(cmd, pipelineVoxels);
				scene.drawVoxels(cmd, cascade.view, pipelineVoxels);
				// Each after its own draws, as the parts' are: without them their time went to the mark after them, the
				// first caster pass's ("cascade 5 GrassPass" was the far cascades' voxels and impostors).
				if (marks) {
					rhi->cmdGpuMark(cmd, partMark(layer, "voxels"), false);
				}
			}
			// And the copies it listed as their impostors.
			if (pipelineImpostors) {
				rhi->cmdBindPipeline(cmd, pipelineImpostors);
				rhi->cmdPushConstants(cmd, pipelineImpostors, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
				rhi->cmdSetDepthBias(cmd, 0.f, renderDataHandle.graphics.shadowSlopeBias, depthBiasMost);
				rhi->cmdBindDescriptorSets(cmd, pipelineImpostors, 0, cascade.set.address(), 1, &matrices.offset, 1);
				scene.drawImpostors(cmd, cascade.view, pipelineImpostors);
				if (marks) {
					rhi->cmdGpuMark(cmd, partMark(layer, "impostors"), false);
				}
			}
		}
		if (!skip[layer] && layer < mData.lightSpaceMatrices.size()) {
			const ShadowCascade shadow{ renderDataHandle, cmd, mData.lightSpaceMatrices[layer], frustum,
				mData.lightDirection, texelsPerMetre, static_cast<uint32_t>(layer), layer < firstFar && onlyTheView() };
			for (auto* caster : casters) {
				caster->drawShadowCasters(shadow);
				// And each pass's own casters, by its class.
				if (marks) {
					rhi->cmdGpuMark(cmd, partMark(layer, LoadTrace::plainName(typeid(*caster).name())), false);
				}
			}
		}

		rhi->cmdEndRenderPass(cmd);
		rhi->cmdGpuMark(cmd, kCascadeMarks[(std::min)(layer, std::size(kCascadeMarks) - 1)], false);
	}

	{
		auto* info = SFE::SystemsModule::RenderDebugInfo::instance();
		info->shadowMeshes = groups.size();
		info->shadowFbosTotal = static_cast<uint32_t>(lightFbos.size());
		info->shadowFbos = static_cast<uint32_t>(lightFbos.size());
		info->shadowPipeline = pipelineOpaque[0].get().id;
		info->shadowIntensity = mData.shadowsIntensity;
	}
}

void CascadedShadowPass::updateRenderData(SystemsModule::RenderData& renderDataHandle) {
	auto shadowsComp = ECSHandler::registry().pinComponent<const CascadeShadowComponent>(mShadowSource);

	mData.shadowMapTexture = lightDepthMa;
	mData.shadowMapSampler = lightSampler;
	mData.lightDirection = ECSHandler::registry().pinComponent<const TransformComponent>(mShadowSource)->getForward();
	mData.lightColor = mKeyRadiance;
	mData.resolution = shadowsComp->resolution;
	mData.cameraFarPlane = shadowsComp->cascades.back().viewProjection.getFar();
	mData.shadowCascadeLevels = shadowsComp->shadowCascadeLevels;
	mData.shadows = mShadowSource;
	mData.shadowCascades = shadowsComp->cascades;
	// A light partly spread over the sky casts a lighter shadow (LightSourceComponent::mShadowStrength).
	mData.shadowsIntensity = shadowsComp->shadowIntensity * mKeyShadowStrength;

	renderDataHandle.frame.setData(FrameId::Csm, &mData);
	renderDataHandle.frame.set(FrameId::ShadowCsm, { .texture = lightDepthMa, .sampler = lightSampler });
	renderDataHandle.frame.set(FrameId::ShadowCsmDepth, { .texture = lightDepthMa, .sampler = lightDepthSampler });
}

void CascadedShadowPass::debug(SystemsModule::RenderData& renderDataHandle) {
	return;
	if (ImGui::BeginMainMenuBar()) {
		if (ImGui::BeginMenu("Debug")) {
			if (ImGui::BeginMenu("Shadows debug")) {

				if (mShadowSource) {
					if (ImGui::Button("cache")) {
						ECSHandler::registry().pinComponent<CascadeShadowComponent>(mShadowSource)->cacheMatrices();
					}

					if (ImGui::Button("clear")) {
						ECSHandler::registry().pinComponent<CascadeShadowComponent>(mShadowSource)->clearCacheMatrices();
					}
					static float sunProgress = 0.4f;
					if (ImGui::DragFloat("sun pos", &sunProgress, 0.001f, 0.f)) {
						/*auto x = cosf(Math::radians(-sunProgress * 180.f));
						auto y = sinf(Math::radians(sunProgress * 180.f));
						auto z = sinf(Math::radians(sunProgress * 180.f));*/
						ECSHandler::registry().pinComponent<TransformComponent>(mShadowSource)->setRotate({ -sunProgress * 180.f,0.f, sunProgress * 5.f });
					}
				}
				ImGui::EndMenu();
			}
			ImGui::EndMenu();
		}
	}
	ImGui::EndMainMenuBar();
}
