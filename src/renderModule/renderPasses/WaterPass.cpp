#include "WaterPass.h"
#include "LightingPass.h"

#include <cmath>

#include <algorithm>
#include <iterator>
#include <unordered_map>
#include <utility>

#include "assetsModule/modelModule/Vertex.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/WaterComponent.h"
#include "renderModule/WaterSurface.h"
#include "renderModule/WaterWaves.h"
#include "core/ECSHandler.h"
#include "core/Params.h"
#include "assetsModule/TextureHandler.h"
#include "renderModule/NoiseTextures.h"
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
		                           // sky's share left in the sun's shade (GraphicsSettings::shadowAmbient); w the height
		                           // the wind's waves raise the surface over the eye by, in surface's y
		float surf[4]{};           // x the fetch (WaterSurface::Vertex) under which the waves raise no surf, y over which
		                           // they raise all of it, metres
		// The wind's waves (WaterWaves, sfe_waves.glsl): each band's wavenumber, frequency, first train and trains; each
		// train's wavenumber on x and z, phase and share; each band's amplitude at each fetch step; and x the trains in use,
		// y the metres from the eye the surface rises and falls in full to, z to none past, w the shortest wave it rises by.
		float waveBands[SFE::Render::WaterWaves::kBands][4]{};
		float waveTrains[SFE::Render::WaterWaves::kTrains][4]{};
		float waveHeights[SFE::Render::WaterWaves::kFetchSteps * SFE::Render::WaterWaves::kBands / 4][4]{};
		float waveNear[4]{};
		// The wakes (WaterWaves::Wake, sfe_waves.glsl sfeWakes): x the places of each one's track, y its length; the square
		// it lies in; each place, the newest first: x, z, when, how fast; how high the wake starts at each.
		float wakeHeads[SFE::Render::WaterWaves::kWakes][4]{};
		float wakeBoxes[SFE::Render::WaterWaves::kWakes][4]{};
		float wakePoints[SFE::Render::WaterWaves::kWakes * (SFE::Render::WaterWaves::kWakePoints + 1)][4]{};
		float wakeHeights[SFE::Render::WaterWaves::kWakes * (SFE::Render::WaterWaves::kWakePoints + 1) / 4][4]{};
		// The water's look (lookOf), as SFE_WATER_LOOK in sfe_water.glsl lays it out: shallow, deep, foamLook, foamLines,
		// lightLook, underLook, styleLook, underTone, shoreLook.
		float waterLook[9][4]{};
	};
	static_assert(SFE::Render::WaterWaves::kFetchSteps * SFE::Render::WaterWaves::kBands % 4 == 0, "the heights fill whole vec4s");
	static_assert(SFE::Render::WaterWaves::kWakes * (SFE::Render::WaterWaves::kWakePoints + 1) % 4 == 0, "the wakes' heights fill whole vec4s");
	static_assert(SFE::Render::WaterWaves::kWakes == 4 && SFE::Render::WaterWaves::kWakePoints + 1 == 49, "as sfe_water.glsl has them");

	// The tiles the surface is drawn in, metres a side, and how many times finer the triangles of those near the eye are
	// cut each way: four of the fine steps are the shortest wave the surface rises by (shorter ones only its slope shows).
	constexpr float kTile = 32.f;
	constexpr int kFiner = 6;
	float& wavesNear() {
		static float& metres = SFE::Params::value("Water", "waves near", 18.f, { .help = "Metres from the eye to which the "
			"water's surface rises and falls with the wind's waves in full.", .min = 0.f, .max = 100.f });
		return metres;
	}
	float& wavesFar() {
		static float& metres = SFE::Params::value("Water", "waves far", 30.f, { .help = "Metres from the eye past which the "
			"water's surface lies at its level, its slope alone showing the waves (the surface is drawn finer to here).", .min = 0.f, .max = 150.f });
		return metres;
	}

	// Metres over the surface over the eye within which the eye under the water pass is drawn: the near plane can dip
	// under the waves there.
	float& underwaterMargin() {
		static float& metres = SFE::Params::value("Water", "under margin", 0.5f, { .help = "Metres over the water's "
			"surface over the eye within which the view is still drawn as cut by the water line.", .min = 0.f, .max = 3.f });
		return metres;
	}

	int64_t tileKey(const int x, const int z) {
		return static_cast<int64_t>((static_cast<uint64_t>(static_cast<uint32_t>(x)) << 32) | static_cast<uint32_t>(z));
	}
	int tileX(const int64_t key) {
		return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint64_t>(key) >> 32));
	}
	int tileZ(const int64_t key) {
		return static_cast<int32_t>(static_cast<uint32_t>(static_cast<uint64_t>(key) & 0xffffffffu));
	}

	// The triangles `count` corners from `triangles`, each cut into kFiner^2, every corner's height, flow and fetch carried
	// between its own.
	std::vector<SFE::Render::WaterSurface::Vertex> finer(const SFE::Render::WaterSurface::Vertex* triangles, const uint32_t count) {
		using Vertex = SFE::Render::WaterSurface::Vertex;
		std::vector<Vertex> out;
		out.reserve(static_cast<size_t>(count) * kFiner * kFiner);
		const auto at = [](const Vertex& a, const Vertex& b, const Vertex& c, const int i, const int j) {
			const float u = static_cast<float>(i) / kFiner;
			const float v = static_cast<float>(j) / kFiner;
			const float w = 1.f - u - v;
			return Vertex{ a.x * w + b.x * u + c.x * v, a.y * w + b.y * u + c.y * v, a.z * w + b.z * u + c.z * v,
				a.flowX * w + b.flowX * u + c.flowX * v, a.flowZ * w + b.flowZ * u + c.flowZ * v, a.fetch * w + b.fetch * u + c.fetch * v };
		};
		for (uint32_t t = 0; t + 2 < count; t += 3) {
			const Vertex& a = triangles[t];
			const Vertex& b = triangles[t + 1];
			const Vertex& c = triangles[t + 2];
			for (int j = 0; j < kFiner; ++j) {
				for (int i = 0; i + j < kFiner; ++i) {
					out.insert(out.end(), { at(a, b, c, i, j), at(a, b, c, i + 1, j), at(a, b, c, i, j + 1) });
					if (i + j + 1 < kFiner) {
						out.insert(out.end(), { at(a, b, c, i + 1, j), at(a, b, c, i + 1, j + 1), at(a, b, c, i, j + 1) });
					}
				}
			}
		}
		return out;
	}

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

	// How much clearer the water's look makes the scene's water than its own clarity (WaterComponent::clarity).
	float& clarityScale() {
		static float& scale = SFE::Params::value("Water look", "clarity", 1.f, { .help = "Times the water's own clarity "
			"(the metres through which what lies under it shows) the look makes it.", .min = 0.05f, .max = 10.f });
		return scale;
	}

	// The water's look, the Params group "Water look": its colours by depth, its surf's lines, its caustics and glints and
	// what the eye under it sees, as SFE_WATER_LOOK lays them out. The code's values are a plain clear water's; an
	// application's numbers file gives its own.
	void lookOf(WaterParams& params) {
		// In SFE_WATER_LOOK's order, four to a vec4; a slot with no name is unused, left 0.
		struct Number {
			const char* name;
			float value;
			float least;
			float most;
			const char* help;
		};
		static const Number numbers[] = {
			{ "shallow r", 0.3f, 0.f, 1.f, "The water's colour where it is shallow (what it gives back of the light on it, as a ground's albedo)." },
			{ "shallow g", 0.45f, 0.f, 1.f, nullptr },
			{ "shallow b", 0.45f, 0.f, 1.f, nullptr },
			{ "deep from", 1.5f, 0.05f, 10.f, "Metres down the water has turned from its shallow colour to its deep one (1 - 1/e of the way)." },
			{ "deep r", 0.02f, 0.f, 1.f, "The water's colour where it is deep." },
			{ "deep g", 0.06f, 0.f, 1.f, nullptr },
			{ "deep b", 0.1f, 0.f, 1.f, nullptr },
			{ "mirror", 1.f, 0.f, 1.f, "The share of the reflection the water keeps (1 all a mirror's, by Fresnel)." },
			{ "foam r", 0.95f, 0.f, 2.f, "The surf's colour (over 1 brighter than a white ground in the same light)." },
			{ "foam g", 0.95f, 0.f, 2.f, nullptr },
			{ "foam b", 0.95f, 0.f, 2.f, nullptr },
			{ "foam", 1.f, 0.f, 1.f, "How much of the surf is drawn (0 none)." },
			{ "foam reach", 1.5f, 0.f, 10.f, "Metres out from the water's edge the surf's lines reach in a middling wind." },
			{ "foam spacing", 0.7f, 0.05f, 5.f, "Metres between the surf's lines." },
			{ "foam line", 0.1f, 0.f, 1.f, "Metres across one of the surf's lines." },
			{ "foam edge", 0.15f, 0.f, 2.f, "Metres across the band of surf hugging the water's edge." },
			{ "caustics", 1.5f, 0.f, 6.f, "How much brighter the caustics' lines make the bottom at their brightest, just under the surface." },
			{ "caustic size", 0.8f, 0.05f, 5.f, "Metres across one cell of the caustics' net." },
			{ "glints", 0.f, 0.f, 20.f, "How bright the small stars the sun flashes off the waves are (0 none)." },
			{ "glint cell", 0.4f, 0.02f, 5.f, "Metres between the glints, at most one in each cell this wide." },
			{ "under sight", 8.f, 0.3f, 60.f, "Metres the eye under the water sees before the water's colour hides what is there." },
			{ "shafts", 0.f, 0.f, 10.f, "How bright the sun's shafts down through the water are, seen from under it." },
			{ "specks", 0.f, 0.f, 1.f, "How much of the specks drifting in the water shows to the eye under it." },
			{ "bubbles", 0.f, 0.f, 1.f, "How much of the bubbles rising through the water shows to the eye under it." },
			{ "reflection tint", 0.f, 0.f, 1.f, "How far what the water mirrors takes on the water's own colour, its brightness kept (0 as it is, 1 all the water's hue)." },
			{ "bands", 0.f, 0.f, 1.f, "How much of a drawn swell the surface shows: flat shapes darker and lighter than the water by the way they face the light, bending what is seen through it, in place of the fine ripples (0 none)." },
			{ "band size", 0.9f, 0.1f, 10.f, "Metres across one shape of the drawn swell." },
			{},
			{ "sparkle spread", 0.f, 0.f, 1.f, "How far off the sun's path on the water the glints still show (0 only on it, 1 over all the water in the sun)." },
			{ "sparkle size", 2.5f, 0.5f, 12.f, "Pixels across a glint's round dot." },
			{ "under dark", 0.f, 0.f, 1.f, "Under the water, how much darker the view is down and far off than up towards the surface, and what lies deep than what lies shallow (0 one fog all round)." },
			{ "sun glow", 0.f, 0.f, 20.f, "How bright the sun shows up through the surface to the eye under the water (0 none)." },
			{ "caustic width", 0.07f, 0.02f, 0.6f, "How wide the caustics' lines are, of a cell: thin and crisp at the least, soft broad ribbons of light at the most." },
			{ "foam rim", 0.f, 0.f, 1.f, "Metres (as the surf's are counted, out from the water's edge) of a white rim where the water touches the shore and what stands in it, inside the surf's band (0 none)." },
			{},
			{},
		};
		static_assert(std::size(numbers) == sizeof(WaterParams::waterLook) / sizeof(float), "every field of the look has its number");
		static const std::vector<float*> values = [] {
			std::vector<float*> out;
			static float unused = 0.f;
			for (const auto& n : numbers) {
				out.push_back(n.name ? &SFE::Params::value("Water look", n.name, n.value, { .help = n.help, .min = n.least, .max = n.most }) : &unused);
			}
			return out;
		}();
		for (size_t i = 0; i < values.size(); ++i) {
			params.waterLook[i / 4][i % 4] = *values[i];
		}
	}

	// The water the water's passes draw, given to `use`: the scene's first water surface with a place, in a scene with a
	// sky. False with no sky or no water. What makes the passes (waterUnderSky) and what they draw (waterParams).
	template <typename Use>
	bool sceneWater(Use&& use) {
		if (!SFE::Render::Atmosphere::sceneSky(false)) {
			return false;
		}
		if (const auto water = SFE::Render::Atmosphere::sceneWater()) {
			use(water->water, water->at);
			return true;
		}
		return false;
	}

	// The scene's water under its sky, as the shaders take it: false with no sky or no water.
	bool waterParams(const SFE::SystemsModule::RenderData& renderData, WaterParams& params) {
		if (!SFE::Render::Atmosphere::skyParams(renderData, params.sky)) {
			return false;
		}
		return sceneWater([&](const auto& water, const auto& pos) {
			params.surface[0] = pos.x;
			params.surface[1] = pos.y;
			params.surface[2] = pos.z;
			params.surface[3] = water.size * 0.5f;
			// Of a surface of varying height, what is over the eye: all the pass under it needs to know. With the wind's waves
			// on it, as they rise and fall there.
			const float eyeX = params.sky.cameraPos[0];
			const float eyeZ = params.sky.cameraPos[2];
			float fetch = 2.f * params.surface[3];
			if (SFE::Render::WaterSurface::has()) {
				params.surface[1] = SFE::Render::WaterSurface::levelAt(eyeX, eyeZ);
				fetch = SFE::Render::WaterSurface::fetchAt(eyeX, eyeZ);
			}
			const auto waves = SFE::Render::WaterWaves::now();
			const float overEye = SFE::Render::WaterWaves::at(waves, eyeX, eyeZ, fetch, SFE::Render::WaterWaves::clock()).height;
			params.surface[1] += overEye;
			for (int b = 0; b < SFE::Render::WaterWaves::kBands; ++b) {
				const auto& band = waves.bands[b];
				params.waveBands[b][0] = band.k;
				params.waveBands[b][1] = band.omega;
				params.waveBands[b][2] = static_cast<float>(band.first);
				params.waveBands[b][3] = static_cast<float>(band.count);
			}
			for (int t = 0; t < waves.count; ++t) {
				const auto& train = waves.trains[t];
				params.waveTrains[t][0] = train.kx;
				params.waveTrains[t][1] = train.kz;
				params.waveTrains[t][2] = train.phase;
				params.waveTrains[t][3] = train.share;
			}
			for (size_t i = 0; i < waves.height.size(); ++i) {
				params.waveHeights[i / 4][i % 4] = waves.height[i];
			}
			params.waveNear[0] = static_cast<float>(waves.count);
			for (int w = 0; w < waves.wakeCount; ++w) {
				const auto& wake = waves.wakes[w];
				params.wakeHeads[w][0] = static_cast<float>(wake.count);
				params.wakeHeads[w][1] = wake.length;
				params.wakeBoxes[w][0] = wake.minX;
				params.wakeBoxes[w][1] = wake.minZ;
				params.wakeBoxes[w][2] = wake.maxX;
				params.wakeBoxes[w][3] = wake.maxZ;
				for (int i = 0; i < wake.count; ++i) {
					const int at = w * (SFE::Render::WaterWaves::kWakePoints + 1) + i;
					const auto& point = wake.points[i];
					params.wakePoints[at][0] = point.x;
					params.wakePoints[at][1] = point.z;
					params.wakePoints[at][2] = point.time;
					params.wakePoints[at][3] = point.speed;
					params.wakeHeights[at / 4][at % 4] = point.height;
				}
			}
			params.look[0] = (std::max)(water.clarity * clarityScale(), 0.1f);
			const auto& screen = SFE::Engine::instance()->getWindow()->getScreenData();
			params.look[1] = 1.f / static_cast<float>((std::max)(1, screen.renderW));
			params.look[2] = 1.f / static_cast<float>((std::max)(1, screen.renderH));
			// The same switch as the rest of the scene's screen-space reflections: without it the water shows only the sky.
			params.look[3] = renderData.graphics.ssr ? 1.f : 0.f;
			// The scene's own wind, not the settings' look of it: what floats is carried by this one too.
			if (const auto wind = SFE::Render::Atmosphere::sceneWind(false)) {
				const auto current = water.current(*wind);
				params.current = { current.x, current.y, 0.f, 0.f };
			}
			params.current.z = renderData.graphics.shadowAmbient;
			params.current.w = overEye;
			params.surf[0] = surfFrom();
			params.surf[1] = (std::max)(surfFull(), surfFrom() + 1.f);
			params.surf[2] = fetch;
			lookOf(params);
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
	// Its own depth written: raised by the waves near the eye, a crest hides the trough behind it, and without it whichever
	// triangle came last was drawn over the other. What is drawn after it under the surface (rain, drops, glass) is behind
	// it then, as it is; the passes that read the scene under it read the depth copied before (SceneDepthPass).
	desc.depthStencilState.depthWrite = true;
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
	// The surface as triangles: the application's, or the level square of the scene's water (at its level, not the
	// waves' over the eye).
	const float still = params.surface[1] - params.current.w;
	const float squareKey = params.surface[0] * 3.f + still * 5.f + params.surface[2] * 7.f + params.surface[3] * 11.f;
	const bool square = !WaterSurface::has();
	const auto makeBuffer = [rhi](const std::vector<WaterSurface::Vertex>& vertices, const char* name) {
		BufferDesc vertexDesc;
		vertexDesc.size = (std::max)(vertices.size() * sizeof(WaterSurface::Vertex), size_t{ 16 });
		vertexDesc.usage = BufferUsage::Vertex;
		vertexDesc.cpuAccess = CpuAccess::None;
		vertexDesc.debugName = name;
		return own(rhi->createBuffer(vertexDesc, vertices.data()));
	};
	if (!mVertices || mVerticesVersion != WaterSurface::version() || (square && mVerticesSquare != squareKey)) {
		mTileVertices.clear();
		mTiles.clear();
		mFine.clear();
		mTileOver = 0.f;
		mFineStep = 0.f;
		if (square) {
			const float x0 = params.surface[0] - params.surface[3];
			const float x1 = params.surface[0] + params.surface[3];
			const float z0 = params.surface[2] - params.surface[3];
			const float z1 = params.surface[2] + params.surface[3];
			const float y = still;
			// The square's fetch its own side.
			const float fetch = 2.f * params.surface[3];
			mTileVertices = { { x0, y, z1, 0.f, 0.f, fetch }, { x0, y, z0, 0.f, 0.f, fetch }, { x1, y, z1, 0.f, 0.f, fetch },
				{ x1, y, z0, 0.f, 0.f, fetch }, { x1, y, z1, 0.f, 0.f, fetch }, { x0, y, z0, 0.f, 0.f, fetch } };
		}
		else {
			// In tiles by where each triangle's middle is, each tile's triangles one run of the buffer.
			const auto& all = WaterSurface::triangles();
			std::unordered_map<int64_t, std::vector<uint32_t>> byTile;
			std::vector<int64_t> order;
			float longest = 0.f;
			for (uint32_t t = 0; t + 2 < all.size(); t += 3) {
				const auto& a = all[t];
				const auto& b = all[t + 1];
				const auto& c = all[t + 2];
				const int tx = static_cast<int>(std::floor((a.x + b.x + c.x) / (3.f * kTile)));
				const int tz = static_cast<int>(std::floor((a.z + b.z + c.z) / (3.f * kTile)));
				auto& list = byTile[tileKey(tx, tz)];
				if (list.empty()) {
					order.push_back(tileKey(tx, tz));
				}
				list.push_back(t);
				longest = (std::max)({ longest, std::hypot(a.x - b.x, a.z - b.z), std::hypot(b.x - c.x, b.z - c.z), std::hypot(c.x - a.x, c.z - a.z) });
			}
			mTileVertices.reserve(all.size());
			for (const auto key : order) {
				Tile tile;
				tile.x = tileX(key);
				tile.z = tileZ(key);
				tile.first = static_cast<uint32_t>(mTileVertices.size());
				for (const auto t : byTile[key]) {
					mTileVertices.insert(mTileVertices.end(), { all[t], all[t + 1], all[t + 2] });
				}
				tile.count = static_cast<uint32_t>(mTileVertices.size()) - tile.first;
				mTiles.push_back(tile);
			}
			mTileOver = longest;
			mFineStep = longest / static_cast<float>(kFiner);
		}
		mVertices = makeBuffer(mTileVertices, "water surface");
		mVertexCount = static_cast<uint32_t>(mTileVertices.size());
		mVerticesVersion = WaterSurface::version();
		mVerticesSquare = squareKey;
	}
	// Near the eye the wind's waves raise and lower the surface (water.vs): its tiles there drawn from their finer cut,
	// out to where none of a coarse triangle's corners is near enough to be raised.
	const bool waving = !mTiles.empty() && wavesFar() > wavesNear() && mFineStep > 0.f;
	params.waveNear[1] = waving ? wavesNear() : 0.f;
	params.waveNear[2] = waving ? wavesFar() : 0.f;
	params.waveNear[3] = 4.f * mFineStep;
	const auto block = rhi->allocTransient(params);
	const auto skyLut = Render::Atmosphere::skyTexture();
	const auto clouds = Render::Atmosphere::cloudTexture();
	// The clouds the water reflects, marched coarsely (sfeCloudsSeen): their shapes and where they are.
	const auto cloudShape = Render::Atmosphere::cloudShape();
	const auto cloudWeather = Render::Atmosphere::cloudWeather();
	// The fine ripple map, made in code (NoiseTextures::waterRipple), read with the pass's own sampler.
	const auto& ripple = NoiseTextures::texture2D("builtin:noise:water ripple", NoiseTextures::kWaterRippleSide, NoiseTextures::waterRipple);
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
		{ .set = set, .binding = 22, .images{ { ripple.texture, mRipple } } },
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
		rhi->cmdBindVertexBuffer(cmd, 0, mVertices, 0);
		if (!waving) {
			rhi->cmdDraw(cmd, mVertexCount);
		}
		else {
			const float eyeX = params.sky.cameraPos[0];
			const float eyeZ = params.sky.cameraPos[2];
			// How far the eye is from the square its triangles reach over: a tile's own, grown by a triangle's length.
			const auto awayOf = [&](const int x, const int z) {
				const float x0 = static_cast<float>(x) * kTile - mTileOver;
				const float z0 = static_cast<float>(z) * kTile - mTileOver;
				const float x1 = static_cast<float>(x + 1) * kTile + mTileOver;
				const float z1 = static_cast<float>(z + 1) * kTile + mTileOver;
				const float dx = (std::max)({ x0 - eyeX, 0.f, eyeX - x1 });
				const float dz = (std::max)({ z0 - eyeZ, 0.f, eyeZ - z1 });
				return std::sqrt(dx * dx + dz * dz);
			};
			std::vector<const Fine*> near;
			uint32_t runFirst = 0;
			uint32_t runCount = 0;
			for (const auto& tile : mTiles) {
				if (awayOf(tile.x, tile.z) < wavesFar()) {
					auto& cut = mFine[tileKey(tile.x, tile.z)];
					if (!cut.vertices) {
						const auto pieces = finer(mTileVertices.data() + tile.first, tile.count);
						cut.vertices = makeBuffer(pieces, "water surface near the eye");
						cut.count = static_cast<uint32_t>(pieces.size());
					}
					near.push_back(&cut);
					continue;
				}
				if (runCount > 0 && runFirst + runCount == tile.first) {
					runCount += tile.count;
					continue;
				}
				if (runCount > 0) {
					rhi->cmdDraw(cmd, runCount, 1, runFirst);
				}
				runFirst = tile.first;
				runCount = tile.count;
			}
			if (runCount > 0) {
				rhi->cmdDraw(cmd, runCount, 1, runFirst);
			}
			for (const auto* cut : near) {
				rhi->cmdBindVertexBuffer(cmd, 0, cut->vertices, 0);
				rhi->cmdDraw(cmd, cut->count);
			}
			// Tiles gone a tile's length past the reach let go, so going along an edge does not cut one again and again.
			for (auto it = mFine.begin(); it != mFine.end();) {
				it = awayOf(tileX(it->first), tileZ(it->first)) > wavesFar() + kTile ? mFine.erase(it) : std::next(it);
			}
		}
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
	// With the eye under the surface over it, or just over it: the near plane may be cut by the water line then, and
	// the pass draws the water under it (water_under.fs leaves the pixels whose view starts in the air as they are).
	const float* eye = params.sky.cameraPos;
	if (eye[1] >= params.surface[1] + underwaterMargin() || std::fabs(eye[0] - params.surface[0]) >= params.surface[3]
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
