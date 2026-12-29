#include "mathModule/Angles.h"
#include "mathModule/Smooth.h"
#include "renderModule/BufferRoom.h"
#include "renderModule/PerFrame.h"
#include "renderModule/renderPasses/ScatterPass.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string>
#include <unordered_map>

#include <imgui.h>
#include <json/value.h>
#include <json/writer.h>

#include "renderModule/MaterialTextures.h"
#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/ScatterComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/Pending.h"
#include "core/Params.h"
#include "debugModule/Benchmark.h"
#include "debugModule/DebugPanels.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"
#include "propertiesModule/SceneEvents.h"
#include "renderModule/GBuffer.h"
#include "renderModule/LodRule.h"
#include "renderModule/Scatter.h"
#include "renderModule/ScatterRules.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Utils.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "systemsModule/Ground.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

namespace SFE::Render {
	// What the scatter's shaders read: the things, models, shapes and poses, the field's block, the draws' push, the
	// cull's head and the place step's jobs (sfe_scatter.glsl).
#include "../../../bin/shaders/sfe_scatter.glsl"
}
using SFE::Render::SfeScatterPlaced;
using SFE::Render::SfeScatterModel;
using SFE::Render::SfeScatterShape;
using SFE::Render::SfeScatterPose;
using SFE::Render::SfeScatterBlock;
using SFE::Render::SfeScatterDraw;
using SFE::Render::SfeScatterCullHead;

namespace {
	// A layer that tiles the ground (Scatter::Layer::tiles) put shorter at a point is drawn shorter there down to this share
	// of its height, its blades leaning no flatter than that, and sinks into the ground by the rest (scatter.vs).
	float& kTileFlattest = SFE::Params::value("Scatter", "tileFlattest", 1.f,
		{ .help = "The least share of its height a tile of a layer that tiles the ground is drawn at as it is put shorter; shorter still it sinks into the ground by the rest (1: it only sinks).", .min = 0.f, .max = 1.f });
}
using SFE::Render::SfeScatterJob;
using SFE::Render::kSfeScatterTextures;

namespace {
	using namespace SFE::Render;
	namespace Rules = SFE::Render::ScatterRules;

	// Metres a chunk of a layer's grid is along a side: placed, held and let go as one.
	constexpr float kChunk = 16.f;
	// Metres along a side of a square of the field's lowest and highest ground (a chunk's box).
	constexpr float kBandCell = 32.f;
	// The map's texels a metre, and the most it may have along a side.
	constexpr float kMapTexelsPerMetre = 0.8f;
	constexpr uint32_t kMaxMapSize = 4096;
	// Metres round a prop's bounds kept clear, so nothing pokes through its sides.
	constexpr float kPropMargin = 0.1f;
	// Metres a thing's shadow can reach past its chunk: half a metre of grass under a sun a dozen degrees up.
	constexpr float kShadowReach = 3.f;
	// A shape's levels: every card, its biggest cards alone, its fewest; and the eye's run of them with the far ones on the
	// skyline, drawn at the coarsest.
	constexpr uint32_t kLevels = 3;
	constexpr uint32_t kRunLevels = 4;
	// scatter_cull.cs's: the words of each list's count of draws before the draws; the numbers it counts.
	constexpr uint32_t kListCounts = 64;
	constexpr uint32_t kStats = 32;
	constexpr uint32_t kStatShadowTriangles = 17;
	constexpr uint32_t kStatPlaces = 18;
	constexpr uint32_t kCullCascades = 6;
	// A place's pose (SfeScatterPose); and the most workgroups its pass is dispatched in.
	constexpr size_t kPoseBytes = sizeof(SfeScatterPose);
	constexpr uint32_t kPoseGroupsMost = 2048;
	// The most textures all the layers' models bring (sfe_scatter.glsl, kSfeScatterTextures).
	constexpr uint32_t kTextures = static_cast<uint32_t>(kSfeScatterTextures);
	// Each slot's words in the counts: how many things it holds.
	constexpr uint32_t kCountWords = 1;
	// The skyline: bearings round the eye, and lattices of the far ones (the finest and three coarser, each twice the one
	// before).
	constexpr int kSkylineBins = 512;
	constexpr int kFarLattices = 4;
	constexpr uint32_t kNoSlot = 0xffffffffu;
	constexpr uint32_t kUnknownCount = 0xffffffffu;
	constexpr uint32_t kNone = 0xffffffffu;

	enum Zone : int { ZoneFull = 1, ZoneCards, ZoneFewest, ZoneThinned, ZoneFading, ZoneFar, ZoneCount };
	constexpr const char* kZoneNames[] = { "", "full", "cards", "fewest", "thinned", "fading", "far" };

	struct Vertex {
		float position[3]{}; // metres, as the model has it
		float normal[3]{};
		float uv[3]{}; // xy its texture's, z its shape
		float foot[2]{}; // where its card is rooted, x and z (ScatterRules::cardFeet)
	};

	uint64_t chunkKey(const uint32_t layer, const int cx, const int cz) {
		return (static_cast<uint64_t>(layer) << 56) | (static_cast<uint64_t>(static_cast<uint32_t>(cx) & 0xfffffffu) << 28)
			| (static_cast<uint32_t>(cz) & 0xfffffffu);
	}
	int unpack28(const uint64_t bits) {
		return static_cast<int32_t>(static_cast<uint32_t>(bits & 0xfffffffu) << 4) >> 4;
	}
	uint32_t keyLayer(const uint64_t key) { return static_cast<uint32_t>(key >> 56); }
	int keyX(const uint64_t key) { return unpack28(key >> 28); }
	int keyZ(const uint64_t key) { return unpack28(key); }

	// What the last frame drew, for the "scatter" command and the Scatter panel; main thread.
	struct Stats {
		uint32_t chunksHeld = 0;
		uint32_t chunksDrawn = 0;
		uint32_t chunksPlaced = 0;
		uint32_t chunksWaiting = 0;
		uint32_t poolThings = 0;
		std::array<uint32_t, ZoneCount> instances{};
		std::array<uint64_t, ZoneCount> triangles{};
		uint32_t shadowCascades = 0;
		uint64_t shadowTriangles = 0;
		double prepareMs = 0.0;
		std::vector<std::array<float, 3>> layers; // each layer's full, fade and reach, metres

		uint32_t things() const {
			uint32_t all = 0;
			for (const auto n : instances) {
				all += n;
			}
			return all;
		}
		uint64_t allTriangles() const {
			uint64_t all = 0;
			for (const auto n : triangles) {
				all += n;
			}
			return all;
		}
		std::string text() const {
			char line[256];
			std::string said;
			std::snprintf(line, sizeof(line), "chunks %u held, %u drawn, %u placed, %u waiting; pool %u things; prepare %.2f ms\n", chunksHeld,
				chunksDrawn, chunksPlaced, chunksWaiting, poolThings, prepareMs);
			said += line;
			std::snprintf(line, sizeof(line), "things %u, %.1fk triangles\n", things(), static_cast<double>(allTriangles()) / 1000.0);
			said += line;
			for (int zone = ZoneFull; zone < ZoneCount; ++zone) {
				std::snprintf(line, sizeof(line), "  %-8s %7u %9.1fk triangles\n", kZoneNames[zone], instances[zone], static_cast<double>(triangles[zone]) / 1000.0);
				said += line;
			}
			std::snprintf(line, sizeof(line), "shadows: %u cascades, %.1fk triangles", shadowCascades, static_cast<double>(shadowTriangles) / 1000.0);
			said += line;
			return said;
		}
		Json::Value json() const {
			Json::Value out;
			out["chunksHeld"] = chunksHeld;
			out["chunksDrawn"] = chunksDrawn;
			out["chunksPlaced"] = chunksPlaced;
			out["chunksWaiting"] = chunksWaiting;
			out["poolThings"] = poolThings;
			out["things"] = things();
			out["triangles"] = static_cast<Json::UInt64>(allTriangles());
			for (int zone = ZoneFull; zone < ZoneCount; ++zone) {
				out["zones"][kZoneNames[zone]]["things"] = instances[zone];
				out["zones"][kZoneNames[zone]]["triangles"] = static_cast<Json::UInt64>(triangles[zone]);
			}
			out["shadowCascades"] = shadowCascades;
			out["shadowTriangles"] = static_cast<Json::UInt64>(shadowTriangles);
			out["prepareMs"] = prepareMs;
			const auto declared = Scatter::layers();
			for (size_t l = 0; l < layers.size() && l < declared.size(); ++l) {
				auto& layer = out["layers"][declared[l].name];
				layer["full"] = layers[l][0];
				layer["fadeFrom"] = layers[l][1];
				layer["reach"] = layers[l][2];
			}
			return out;
		}
	};
	Stats gStats;
}

struct ScatterPass::State {
	// The layers as declared, and what the pass made of them.
	struct LayerHeld {
		Scatter::Layer decl;
		uint32_t firstKind = 0; // into `kinds`
		float leastSize = 0.f;  // the smallest size its kinds are seen as
		float meanSize = 0.f;   // and their mean: the skyline's height
		float tallest = 0.f;    // metres its tallest model stands at scale 1
		int cells = 1;          // a chunk's cells along a side
		bool on = false;        // grows on the field taken
		// This frame's, by how big its kinds look: the reach of the farthest-reaching, where the least starts to thin,
		// and where the farthest-reaching starts to shrink away.
		float reach = 0.f;
		float full = 0.f;
		float fadeFrom = 0.f;
	};
	struct KindHeld {
		uint32_t layer = 0;
		uint32_t firstModel = 0;
		uint32_t models = 0;
		float size = 0.f;
		float height = 0.f; // its tallest model's
	};
	struct ModelHeld {
		uint32_t kind = 0;
		uint32_t firstShape = 0;
		uint32_t shapes = 0;
		float height = 0.f;
		float reach = 0.f;
	};
	struct ShapeHeld {
		SfeScatterShape row{};
		bool solid = false;
	};
	std::vector<LayerHeld> layers;
	std::vector<KindHeld> kinds;
	std::vector<ModelHeld> models;
	std::vector<ShapeHeld> shapes;
	std::vector<uint32_t> drawOrder; // the shapes by their place in the draw order, the solid ones last
	uint32_t restShapes = 0;          // the shapes drawn before the solid ones
	BufferHandle vertices{};
	BufferHandle indices{};
	BufferHandle modelTable{};
	BufferHandle shapeTable{};
	BufferHandle layerTable{};
	std::vector<TextureHandle> textures; // the slots of scatterTextures
	AssetsModule::TextureStreaming::Held held;
	SamplerHandle textureSampler{};
	SamplerHandle nearest{};
	uint64_t changesSeen = 0;

	// The field taken.
	bool enabled = false;
	ComponentsModule::HeightfieldComponent field;
	ecss::EntityId fieldOf = ecss::INVALID_ID;
	float fieldPos[3]{};
	// Its land laid anew since the last frame, left on the world's thread (Ground::onRelaid).
	std::mutex relaidMutex;
	std::vector<Ground::Relaid> relaid;
	float minHeight = 0.f;
	float maxHeight = 0.f;
	TextureHandle heights{};
	int bandSide = 0;
	std::vector<float> bandMin;
	std::vector<float> bandMax;
	// The application's map, baked once and read back.
	TextureHandle map{};
	FramebufferHandle mapFbo{};
	uint32_t mapSize = 0;
	bool mapBaked = false;
	uint32_t framesSinceBake = 0;
	std::vector<uint8_t> mapTexels; // RGBA8, rows top-down: the texture's last row first
	int mapSide = 0;
	RenderPassHandle mapPass{};
	PipelineHandle mapPipeline{};
	DescriptorSetLayoutHandle mapLayout{};
	DescriptorSetHandle mapSet{};
	SfeScatterBlock block{};
	TransientAllocation blockAlloc{};

	// The chunks held: by layer and cell (chunkKey). A slot of the pool once placed, as big as its band keeps.
	struct Chunk {
		uint32_t slot = kNoSlot;
		uint32_t count = kUnknownCount;
		int band = 0;
		bool grows = true;     // the layer's channels of the map reach it
		bool queued = false;   // its placement is in this frame's list
		uint64_t serial = 0;   // which placement of its slot it is, for the count read back to know it
		float low = 0.f;       // the lowest and highest its things can stand, world
		float high = 0.f;
	};
	std::unordered_map<uint64_t, Chunk> chunks;
	// The pool: one buffer of things, cut into slots of the sizes the chunks have asked for; a slot let go waits the
	// frames in flight out, then is taken again by a chunk of its size. Grown, the old is copied into the new on the GPU.
	struct Slot {
		uint32_t first = 0;
		uint32_t room = 0;
	};
	std::vector<Slot> slots;
	std::unordered_map<uint32_t, std::vector<uint32_t>> freeByRoom;
	std::vector<std::pair<uint32_t, uint64_t>> limbo;
	BufferHandle pool{};
	uint32_t poolRoom = 0; // things it holds
	uint32_t poolUsed = 0;
	BufferHandle counts{};
	uint32_t countsRoom = 0; // slots it holds
	struct Copy {
		BufferHandle from{};
		BufferHandle to{};
		size_t bytes = 0;
	};
	std::vector<Copy> copies; // the grown buffers' old contents, copied in before the frame's placement
	uint64_t frame = 0;
	uint64_t placeSerial = 0;
	std::vector<uint64_t> placeQueue; // this frame's, nearest first
	// The chunks wanted placed and not yet, and those placed whose counts are not read back yet, and the frame whose world
	// they are of (prepare writes them on the device's thread, the count first): told to what waits for the picture.
	std::atomic<uint32_t> left{ 0 };
	std::atomic<uint64_t> leftOn{ 0 };
	SFE::Pending::Source pending{ "scattered chunks", [this] { return size_t{ left.load() }; },
		[this] { return SFE::Pending::onDevice(leftOn.load()); } };

	// The props' footprints on the field.
	struct Footprint {
		float x = 0.f;
		float z = 0.f;
		float alongX[2]{};
		float alongZ[2]{};
		float half[2]{};
		bool operator==(const Footprint&) const = default;
	};
	std::vector<Footprint> propsNow;
	std::vector<Footprint> footprints;

	// The frame's chunks to sort: their run of the pool and their bounds with their shadows' reach (centre, half size).
	struct DrawnChunk {
		uint32_t first = 0;
		uint32_t room = 0;
		uint32_t slot = 0;
		uint32_t layer = 0;
		uint32_t things = 0; // as many as it holds; till they are read back, as it has room for
		std::array<float, 6> box{};
	};
	std::vector<DrawnChunk> drawn;
	// The things sorted into their lists, and their poses: the GPU's alone, written anew each frame once the frame before
	// has read them, so one of each for all the frames in flight.
	BufferHandle sorted{};
	BufferHandle poses{};
	BufferRoom placesRoom; // the places both have room for
	size_t placesMade = 0;

	// The GPU's work by frame slot.
	struct FrameSlot {
		DescriptorSetHandle cullSet{};
		DescriptorSetHandle placeSet{};
		DescriptorSetHandle poseSet{};
		DescriptorSetHandle drawSet{};
		BufferHandle frameWords{};
		BufferHandle lists{};
		BufferHandle commands{};
		BufferHandle readback{};
		BufferHandle place{};
		BufferHandle feet{};
		BufferHandle footOf{};
		BufferHandle countsBack{};
		size_t frameRoom = 0;
		size_t listsRoom = 0;
		size_t placeRoom = 0;
		size_t feetRoom = 0;
		size_t footOfRoom = 0;
		size_t countsBackRoom = 0;
		std::vector<std::pair<uint64_t, uint64_t>> placed; // the chunks it placed (key, serial), their counts in countsBack
		bool counted = false;
	};
	std::vector<FrameSlot> slotsInFlight;
	size_t slot = 0;
	PipelineHandle placePipeline{};
	DescriptorSetLayoutHandle placeLayout{};
	PipelineHandle cullPipeline{};
	DescriptorSetLayoutHandle cullLayout{};
	PipelineHandle posePipeline{};
	DescriptorSetLayoutHandle poseLayout{};
	DescriptorSetLayoutHandle drawLayout{};
	RenderPassHandle gBufferPass{};
	RenderPassHandle shadowPass{};
	PipelineHandle pipeline{};
	PipelineHandle shadowPipeline{};
	PipelineHandle reliefPipeline{};
	PipelineHandle reliefShadowPipeline{};
	// The shader modules its pipelines are made of.
	std::vector<Held<ShaderModuleHandle>> shaders;
	// Everything the pass made on the device let go of, as the pass goes: the textures and the heights it draws with are
	// the assets', and the camera's matrices the renderer's.
	void letGoOfAll();
	SfeScatterCullHead head{};
	BufferHandle cameraMatrices{};
	std::vector<uint32_t> frameWords;
	std::array<int, 16> cascadeList{};
	bool culled = false;
	bool ready = false;

	// The skyline: the line of the ground against the sky round the eye, the tangent of its highest angle by bearing,
	// each worked out again once the eye has moved off where it was; and the cells near it on each bearing, the far ones.
	struct FarCell {
		float x = 0.f;
		float y = 0.f;
		float z = 0.f;
		float scale = 0.f;
		float yaw = 0.f;
		float shade = 0.f;
		float lot = 0.f;
		uint32_t model = 0;
		int rank = 0;
	};
	struct SkylineNumbers {
		float from = 0.f;
		float far = 0.f;
		float tall = 0.f;
		float spacing = 0.f;
		float grow = 0.f;
		float growMost = 0.f;
		float below = 0.f;
	};
	// The application's callbacks (Scatter::skyline) are taken as each march starts, the march keeping its copies: an
	// application sets them anew as it takes a scene, whichever of the two hears of the scene first.
	struct SkylineWork {
		std::array<float, 3> eye{};
		std::vector<int> bins;
		std::vector<float> lines;
		std::vector<std::vector<FarCell>> cells;
		Scatter::StandsOver standsOver;
		Scatter::SkylineGrows grows;
		SFE::Tasks::Handle done;
	};
	int skylineLayer = -1;
	std::unique_ptr<SkylineWork> skylineWork;
	std::vector<float> skyline;
	std::vector<std::array<float, 3>> skylineEye;
	std::vector<std::vector<FarCell>> farCells;
	std::vector<std::vector<SfeScatterPlaced>> farByShape; // this frame's, by shape

	// The layers' models and what draws them: made as the first scene with a field is taken, so a world with nothing
	// scattered on its ground loads none of it.
	bool made = false;
	void make();
	void loadModels();
	void takeScene(const std::vector<ecss::EntityId>* only);
	void releaseScene();
	void findProps();
	void watchProps();
	void forgetChunk(uint64_t key);
	uint32_t takeSlot(uint32_t room);
	void growPool(uint32_t things);
	void growCounts(uint32_t slots);
	bool layerGrowsIn(uint32_t layer, int cx, int cz) const;
	std::array<float, 4> mapAt(float localX, float localZ) const;
	float groundAt(float localX, float localZ) const;
	void placeChunks(CommandListHandle cmd);
	void cull(CommandListHandle cmd, const std::vector<ShadowCascade>& cascades);
	void drawThings(CommandListHandle cmd, PipelineHandle cards, PipelineHandle relief, SfeScatterDraw params, int cascade);
	void bakeMap(CommandListHandle cmd);
	void skylineBin(const SkylineWork& work, int bin, const SkylineNumbers& numbers, float& line, std::vector<FarCell>& cells) const;
	void silhouettes(const SystemsModule::RenderData& data);
	void waitSkyline();
	// The bands (bandMin, bandMax) of samples x0 to x1, z0 to z1 of `heights` widened by them, and the field's lowest and
	// highest.
	void widenBands(const std::vector<float>& heights, int x0, int z0, int x1, int z1);
	// The land laid anew taken: what stands on it placed again.
	void takeRelaid();
	uint32_t listStart(uint32_t list) const;
};

ScatterPass::ScatterPass() : mState(std::make_unique<State>()) {}

ScatterPass::~ScatterPass() {
	Ground::onRelaid(mState.get(), {});
	mState->waitSkyline();
	mState->letGoOfAll();
	Scatter::taken(false);
}

void ScatterPass::State::letGoOfAll() {
	letGo(vertices, indices, modelTable, shapeTable, layerTable, textureSampler, nearest);
	letGo(map, mapFbo, mapPass, mapPipeline, mapLayout, mapSet);
	letGo(pool, counts, sorted, poses);
	placesRoom = {};
	placesMade = 0;
	for (auto& copy : copies) {
		letGo(copy.from);
	}
	copies.clear();
	for (auto& slot : slotsInFlight) {
		letGo(slot.cullSet, slot.placeSet, slot.poseSet, slot.drawSet, slot.frameWords, slot.lists, slot.commands,
			slot.readback, slot.place, slot.feet, slot.footOf, slot.countsBack);
	}
	slotsInFlight.clear();
	letGo(placePipeline, placeLayout, cullPipeline, cullLayout, posePipeline, poseLayout, drawLayout, gBufferPass, shadowPass);
	letGo(pipeline, shadowPipeline, reliefPipeline, reliefShadowPipeline);
	shaders.clear();
}

void ScatterPass::State::waitSkyline() {
	if (skylineWork && skylineWork->done.valid()) {
		skylineWork->done.wait();
		skylineWork->done.reset();
	}
}

uint32_t ScatterPass::State::listStart(const uint32_t list) const {
	const auto all = static_cast<uint32_t>(shapes.size());
	if (list == 0) {
		return 0;
	}
	if (list == 1) {
		return restShapes * kRunLevels;
	}
	const uint32_t s = (list - 2) / 2;
	return all * kRunLevels + s * all * kLevels + ((list & 1u) != 0 ? restShapes * kLevels : 0u);
}

void ScatterPass::State::loadModels() {
	const auto declared = Scatter::layers();
	{
		// Read side by side: the loop below would wait for each in turn.
		std::vector<std::string> paths;
		for (const auto& layer : declared) {
			for (const auto& kind : layer.kinds) {
				paths.insert(paths.end(), kind.models.begin(), kind.models.end());
			}
		}
		AssetsModule::ModelLoader::instance()->loadAll(paths);
	}
	std::vector<Vertex> vertexData;
	std::vector<uint32_t> indexData;
	auto* white = SFE::Render::whiteTexel();
	const auto slotOf = [&](const TextureHandle texture) -> uint32_t {
		if (!texture) {
			return kNone;
		}
		for (uint32_t i = 0; i < textures.size(); ++i) {
			if (textures[i].id == texture.id) {
				return i;
			}
		}
		if (textures.size() >= kTextures) {
			LogsModule::Logger::LOG_ERROR("Scatter: more than %u textures among the layers' models; the rest drawn with the first", kTextures);
			return 0;
		}
		textures.push_back(texture);
		return static_cast<uint32_t>(textures.size() - 1);
	};
	const auto numbers = Scatter::numbers();
	const float shares[kLevels] = { 1.f, numbers.cardShare, numbers.fewestShare };
	std::vector<std::vector<float>> measuredSizes;
	for (uint32_t l = 0; l < declared.size(); ++l) {
		LayerHeld layer;
		layer.decl = declared[l];
		layer.firstKind = static_cast<uint32_t>(kinds.size());
		layer.leastSize = std::numeric_limits<float>::max();
		measuredSizes.emplace_back();
		float sizes = 0.f;
		for (uint32_t k = 0; k < layer.decl.kinds.size(); ++k) {
			const auto& decl = layer.decl.kinds[k];
			KindHeld kind;
			kind.layer = l;
			kind.firstModel = static_cast<uint32_t>(models.size());
			float ownSize = 0.f;
			for (const auto& path : decl.models) {
				auto* model = AssetsModule::ModelLoader::instance()->load(path);
				if (!model || model->getLODs()->empty() || model->getLODs()->front().meshes.empty()) {
					LogsModule::Logger::LOG_WARNING("Scatter: layer '%s' kind %u: no model at %s", layer.decl.name.c_str(), k, path.c_str());
					continue;
				}
				// Double-sided materials are cards; a single-sided one a solid surface (the glTF's own word: the engine's
				// Mesh::oneSided is the mesh's shape, not its material's sides).
				const auto gltf = FileSystem::readJson(path);
				std::vector<bool> doubleSided;
				for (const auto& material : gltf["materials"]) {
					doubleSided.push_back(material.get("doubleSided", false).asBool());
				}
				ModelHeld held;
				held.kind = static_cast<uint32_t>(kinds.size());
				held.firstShape = static_cast<uint32_t>(shapes.size());
				const size_t modelFirstVertex = vertexData.size();
				size_t meshIndex = 0;
				for (auto* object : model->getLODs()->front().meshes) {
					const auto& mesh = object->mesh;
					if (mesh.vertices.empty() || mesh.indices.empty()) {
						++meshIndex;
						continue;
					}
					auto& material = object->material;
					// Its material's sides by the glTF's material of the same place, all of one where it has one.
					const bool solid = !doubleSided.empty() && !doubleSided[(std::min)(meshIndex, doubleSided.size() - 1)];
					++meshIndex;
					ShapeHeld shape;
					shape.solid = solid;
					const auto shapeIndex = static_cast<uint32_t>(shapes.size());
					const auto firstVertex = static_cast<uint32_t>(vertexData.size());
					const auto& m = object->transform;
					std::vector<std::array<float, 3>> positions;
					positions.reserve(mesh.vertices.size());
					for (const auto& v : mesh.vertices.read()) {
						Vertex out;
						const Math::Vec3 p = Math::Vec3(m[3]) + Math::Vec3(m[0]) * v.position.x + Math::Vec3(m[1]) * v.position.y + Math::Vec3(m[2]) * v.position.z;
						Math::Vec3 n = Math::Vec3(m[0]) * v.normal.x + Math::Vec3(m[1]) * v.normal.y + Math::Vec3(m[2]) * v.normal.z;
						const float length = std::sqrt(n.x * n.x + n.y * n.y + n.z * n.z);
						n = length > 1e-8f ? n / length : Math::Vec3{ 0.f, 1.f, 0.f };
						out.position[0] = p.x;
						out.position[1] = p.y;
						out.position[2] = p.z;
						out.normal[0] = n.x;
						out.normal[1] = n.y;
						out.normal[2] = n.z;
						out.uv[0] = v.texCoords.x;
						out.uv[1] = v.texCoords.y;
						out.uv[2] = static_cast<float>(shapeIndex);
						positions.push_back({ p.x, p.y, p.z });
						vertexData.push_back(out);
					}
					const auto feet = Rules::cardFeet(mesh.indices, positions);
					for (size_t v = 0; v < feet.size(); ++v) {
						std::copy_n(feet[v].data(), 2, vertexData[firstVertex + v].foot);
					}
					// Its levels (Scatter/cardsPixels): every card, its biggest ones alone, its fewest, each coarser one
					// on vertices of its own after the mesh's. A solid one, a surface and not cards, at the simplifier's
					// coarser level for both.
					for (uint32_t level = 0; level < kLevels; ++level) {
						shape.row.firstIndex[level] = static_cast<uint32_t>(indexData.size());
						if (level == 0 || solid) {
							const auto& levelIndices = level == 0 || mesh.lodIndices.empty() ? mesh.indices : mesh.lodIndices.front();
							indexData.insert(indexData.end(), levelIndices.begin(), levelIndices.end());
						}
						else {
							const auto cards = Rules::cardLevel(mesh.indices, positions, shares[level], numbers.cardWiden);
							const auto first = static_cast<uint32_t>(vertexData.size()) - firstVertex;
							for (size_t i = 0; i < cards.from.size(); ++i) {
								Vertex out = vertexData[firstVertex + cards.from[i]];
								std::copy_n(cards.at[i].data(), 3, out.position);
								vertexData.push_back(out);
							}
							for (const auto index : cards.indices) {
								indexData.push_back(first + index);
							}
						}
						shape.row.indexCount[level] = static_cast<uint32_t>(indexData.size()) - shape.row.firstIndex[level];
					}
					shape.row.firstIndex[3] = firstVertex;
					// Its textures: its colour, and a solid one's relief's heights and normals.
					const auto* colour = material.tryGetTexture(SFE::DIFFUSE);
					const auto colourTexture = colour ? SFE::deviceTexture(colour->texture) : TextureHandle{};
					shape.row.textures[0] = slotOf(colourTexture ? colourTexture : white->texture);
					shape.row.textures[1] = kNone;
					shape.row.textures[2] = kNone;
					const auto& relief = material.relief;
					const auto* heightMap = material.tryGetTexture(SFE::HEIGHT);
					const auto* normalMap = material.tryGetTexture(SFE::NORMALS);
					if (solid && relief.depth > 0.f && heightMap && SFE::deviceTexture(heightMap->texture)) {
						shape.row.textures[1] = slotOf(SFE::deviceTexture(heightMap->texture));
						shape.row.textures[2] = normalMap && SFE::deviceTexture(normalMap->texture) ? slotOf(SFE::deviceTexture(normalMap->texture)) : kNone;
						shape.row.textures[3] = heightMap->channels.count > 0 ? heightMap->channels.from[0] : 0u;
						shape.row.relief[0] = relief.depth;
						shape.row.relief[1] = relief.mid;
						shape.row.relief[2] = relief.edgePixels;
						shape.row.relief[3] = relief.far;
						shape.row.relief2[0] = relief.steps;
						shape.row.relief2[1] = relief.shade;
					}
					shape.row.relief2[2] = material.roughness;
					shape.row.relief2[3] = material.specFactor;
					shape.row.tint[0] = material.baseColor.x;
					shape.row.tint[1] = material.baseColor.y;
					shape.row.tint[2] = material.baseColor.z;
					shape.row.tint[3] = layer.decl.tiles ? 1.f : 0.f;
					shape.row.shape[2] = solid ? 1.f : -std::clamp(material.translucency, 0.f, 1.f);
					shape.row.shape[3] = static_cast<float>(models.size());
					shapes.push_back(shape);
				}
				held.shapes = static_cast<uint32_t>(shapes.size()) - held.firstShape;
				if (held.shapes == 0) {
					continue;
				}
				// Its measure, at scale 1: how tall it stands, and from halfway up it to its farthest point.
				float top = 0.f;
				float wide = 0.f;
				for (size_t v = modelFirstVertex; v < vertexData.size(); ++v) {
					top = (std::max)(top, vertexData[v].position[1]);
					wide = (std::max)(wide, std::hypot(vertexData[v].position[0], vertexData[v].position[2]));
				}
				float farthest = 0.f;
				for (size_t v = modelFirstVertex; v < vertexData.size(); ++v) {
					const auto& p = vertexData[v].position;
					const float up = p[1] - top * 0.5f;
					farthest = (std::max)(farthest, std::sqrt(p[0] * p[0] + up * up + p[2] * p[2]));
				}
				held.height = top;
				held.reach = farthest;
				for (uint32_t s = held.firstShape; s < held.firstShape + held.shapes; ++s) {
					shapes[s].row.shape[0] = top;
					shapes[s].row.shape[1] = farthest;
				}
				ownSize += (std::max)(top, wide);
				kind.height = (std::max)(kind.height, top);
				layer.tallest = (std::max)(layer.tallest, top);
				models.push_back(held);
			}
			kind.models = static_cast<uint32_t>(models.size()) - kind.firstModel;
			kind.size = decl.size > 0.f ? decl.size : kind.models > 0 ? ownSize / static_cast<float>(kind.models) : 0.f;
			measuredSizes.back().push_back(kind.models > 0 ? ownSize / static_cast<float>(kind.models) : 0.f);
			if (kind.models > 0) {
				layer.leastSize = (std::min)(layer.leastSize, kind.size);
			}
			sizes += kind.size;
			kinds.push_back(kind);
		}
		if (layer.leastSize == std::numeric_limits<float>::max()) {
			layer.leastSize = 0.f;
		}
		layer.meanSize = layer.decl.kinds.empty() ? 0.f : sizes / static_cast<float>(layer.decl.kinds.size());
		layer.cells = (std::max)(1, static_cast<int>(kChunk / layer.decl.spacing));
		if (layer.decl.tiles && std::fabs(kChunk / static_cast<float>(layer.cells) - layer.decl.spacing) > 1e-3f * layer.decl.spacing) {
			LogsModule::Logger::LOG_WARNING("Scatter: layer '%s' tiles the ground, but its cells are %.4f metres apart, not its %.4f: a chunk's %g metres hold no whole number of them",
				layer.decl.name.c_str(), kChunk / static_cast<float>(layer.cells), layer.decl.spacing, kChunk);
		}
		if (layer.decl.skyline && skylineLayer < 0) {
			skylineLayer = static_cast<int>(l);
		}
		layers.push_back(layer);
	}
	Scatter::measured(std::move(measuredSizes));
	if (shapes.empty()) {
		return;
	}
	for (const bool solid : { false, true }) {
		for (uint32_t s = 0; s < shapes.size(); ++s) {
			if (shapes[s].solid == solid) {
				drawOrder.push_back(s);
			}
		}
		if (!solid) {
			restShapes = static_cast<uint32_t>(drawOrder.size());
		}
	}
	for (uint32_t place = 0; place < drawOrder.size(); ++place) {
		shapes[place].row.indexCount[3] = drawOrder[place];
	}
	auto* rhi = Engine::instance()->rhi();
	const auto upload = [&](const void* data, const size_t bytes, const BufferUsage usage, const char* name) {
		BufferDesc desc;
		desc.size = (std::max)(bytes, size_t{ 16 });
		desc.usage = usage;
		desc.cpuAccess = CpuAccess::None;
		desc.debugName = name;
		desc.always = "what is scattered on the ground is drawn from it every frame";
		std::vector<uint8_t> padded(desc.size, 0);
		std::memcpy(padded.data(), data, bytes);
		return rhi->createBuffer(desc, padded.data());
	};
	vertices = upload(vertexData.data(), vertexData.size() * sizeof(Vertex), BufferUsage::Vertex, "Scatter vertices");
	indices = upload(indexData.data(), indexData.size() * sizeof(uint32_t), BufferUsage::Index, "Scatter indices");
	std::vector<SfeScatterModel> modelRows(models.size());
	for (size_t i = 0; i < models.size(); ++i) {
		const auto& model = models[i];
		const auto& kind = kinds[model.kind];
		const auto& decl = layers[kind.layer].decl.kinds[model.kind - layers[kind.layer].firstKind];
		auto& row = modelRows[i];
		row.seen[0] = kind.size;
		row.seen[1] = decl.stands;
		row.seen[2] = decl.mostGrown;
		row.seen[3] = decl.sway;
		row.measure[0] = model.height;
		row.measure[1] = model.reach;
		row.measure[2] = layers[kind.layer].decl.tiles ? 1.f : 0.f;
		row.more[0] = model.firstShape;
		row.more[1] = model.shapes;
		row.more[2] = decl.word;
		row.more[3] = kind.layer;
	}
	modelTable = upload(modelRows.data(), modelRows.size() * sizeof(SfeScatterModel), BufferUsage::Storage, "Scatter models");
	std::vector<SfeScatterShape> shapeRows(shapes.size());
	for (size_t i = 0; i < shapes.size(); ++i) {
		shapeRows[i] = shapes[i].row;
	}
	shapeTable = upload(shapeRows.data(), shapeRows.size() * sizeof(SfeScatterShape), BufferUsage::Storage, "Scatter shapes");
	// The layers and kinds as scatter_place.cs reads them.
	std::vector<uint32_t> words{ static_cast<uint32_t>(layers.size()), 0u, 0u, 0u };
	for (uint32_t l = 0; l < layers.size(); ++l) {
		const auto& layer = layers[l];
		const float spacing = kChunk / static_cast<float>(layer.cells);
		words.insert(words.end(), { std::bit_cast<uint32_t>(spacing), std::bit_cast<uint32_t>(static_cast<float>(layer.cells)),
			layer.decl.perCell, std::bit_cast<uint32_t>(layer.leastSize) });
		words.insert(words.end(), { layer.firstKind, static_cast<uint32_t>(layer.decl.kinds.size()), l, 0u });
	}
	for (const auto& kind : kinds) {
		words.insert(words.end(), { kind.firstModel, kind.models, std::bit_cast<uint32_t>(kind.height), kind.layer });
	}
	layerTable = upload(words.data(), words.size() * sizeof(uint32_t), BufferUsage::Storage, "Scatter layers");
	for (auto& texture : textures) {
		if (!texture) {
			texture = white->texture;
		}
	}
	// Drawn by this pass alone, near and far at once: every level of them on the device.
	held = AssetsModule::TextureStreaming::Held(textures);
	while (textures.size() < kTextures) {
		textures.push_back(white->texture);
	}
	SamplerDesc sampler;
	sampler.addressU = AddressMode::ClampToEdge;
	sampler.addressV = AddressMode::ClampToEdge;
	textureSampler = rhi->createSampler(sampler);
}

void ScatterPass::State::make() {
	auto& s = *this;
	made = true;
	auto* rhi = Engine::instance()->rhi();
	SamplerDesc nearest;
	nearest.minFilter = FilterMode::Nearest;
	nearest.magFilter = FilterMode::Nearest;
	nearest.addressU = AddressMode::ClampToEdge;
	nearest.addressV = AddressMode::ClampToEdge;
	s.nearest = rhi->createSampler(nearest);
	s.loadModels();
	s.changesSeen = Scatter::changes();
	if (s.shapes.empty()) {
		return;
	}
	auto& user = UserFrameSet::instance();
	const auto slots = frameSlots();

	// The map: baked once, the first frame a field is there for it (its texture and framebuffer are the field's).
	{
		RenderPassDesc passDesc;
		passDesc.colorAttachmentCount = 1;
		passDesc.colorAttachments[0] = { AttachmentLoadOp::Clear, AttachmentStoreOp::Store, { 0.f, 0.f, 0.f, 0.f }, TextureFormat::RGBA8 };
		s.mapPass = rhi->createRenderPass(passDesc);
		DescriptorSetLayoutDesc layoutDesc;
		layoutDesc.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Fragment);
		layoutDesc.bindings.emplace_back(17, DescriptorType::CombinedImageSampler, ShaderStage::Fragment);
		s.mapLayout = rhi->createDescriptorSetLayout(layoutDesc);
		s.mapSet = rhi->allocateDescriptorSet(s.mapLayout);
		auto desc = Utils::screenPipeline(s.shaders, s.mapPass, { s.mapLayout }, "shaders/scatter_map.fs");
		user.extend(desc);
		s.mapPipeline = rhi->createGraphicsPipeline(desc);
	}

	// The placement (scatter_place.cs): the models, the pool, the jobs, the layers, the props' footprints and each job's
	// of them, the slots' counts; the field's block, its heights and the map.
	{
		DescriptorSetLayoutDesc layout;
		for (uint32_t binding = 1; binding <= 7; ++binding) {
			layout.bindings.emplace_back(binding, DescriptorType::StorageBuffer, ShaderStage::Compute);
		}
		layout.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
		layout.bindings.emplace_back(17, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		layout.bindings.emplace_back(18, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		s.placeLayout = rhi->createDescriptorSetLayout(layout);
		ComputePipelineDesc desc;
		desc.compute = keep(s.shaders, rhi->loadShader(ShaderStage::Compute, "shaders/scatter_place.cs"));
		desc.descriptorSetLayouts = { s.placeLayout };
		user.extend(desc);
		desc.pushConstantSize = 4 * sizeof(uint32_t);
		s.placePipeline = desc.compute ? rhi->createComputePipeline(desc) : PipelineHandle{};
	}
	// Every step after the placement has the field's block and heights too (sfe_scatter.glsl declares them for each of
	// them): what the application's hooks there may read of the field.
	// The sort (scatter_cull.cs), with the application's say over what shows.
	{
		DescriptorSetLayoutDesc layout;
		for (uint32_t binding = 1; binding <= 9; ++binding) {
			layout.bindings.emplace_back(binding, DescriptorType::StorageBuffer, ShaderStage::Compute);
		}
		layout.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
		layout.bindings.emplace_back(17, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		s.cullLayout = rhi->createDescriptorSetLayout(layout);
		ComputePipelineDesc desc;
		desc.compute = keep(s.shaders, rhi->loadShader(ShaderStage::Compute, "shaders/scatter_cull.cs"));
		desc.descriptorSetLayouts = { s.cullLayout };
		user.extend(desc);
		desc.pushConstantSize = 4 * sizeof(uint32_t);
		s.cullPipeline = desc.compute ? rhi->createComputePipeline(desc) : PipelineHandle{};
	}
	// The poses (scatter_pose.cs): the models, the camera, the sorted things, their poses, the lists' numbers.
	{
		DescriptorSetLayoutDesc layout;
		layout.bindings.emplace_back(1, DescriptorType::StorageBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(21, DescriptorType::StorageBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(29, DescriptorType::StorageBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(30, DescriptorType::StorageBuffer, ShaderStage::Compute);
		layout.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Compute);
		layout.bindings.emplace_back(17, DescriptorType::CombinedImageSampler, ShaderStage::Compute);
		s.poseLayout = rhi->createDescriptorSetLayout(layout);
		ComputePipelineDesc desc;
		desc.compute = keep(s.shaders, rhi->loadShader(ShaderStage::Compute, "shaders/scatter_pose.cs"));
		desc.descriptorSetLayouts = { s.poseLayout };
		user.extend(desc);
		desc.pushConstantSize = 4 * sizeof(uint32_t);
		s.posePipeline = desc.compute ? rhi->createComputePipeline(desc) : PipelineHandle{};
	}
	// The draws, into the G-buffer GeometryPass has just filled and into a shadow cascade.
	{
		const auto tessellation = ShaderStage::TessControl | ShaderStage::TessEval;
		DescriptorSetLayoutDesc layout;
		layout.bindings.emplace_back(5, DescriptorType::UniformBuffer, ShaderStage::Vertex | ShaderStage::Fragment | tessellation);
		layout.bindings.emplace_back(9, DescriptorType::StorageBuffer, ShaderStage::Vertex | ShaderStage::Fragment | tessellation);
		layout.bindings.push_back({ 22, DescriptorType::CombinedImageSampler, ShaderStage::Fragment | ShaderStage::TessEval, kTextures });
		layout.bindings.emplace_back(29, DescriptorType::StorageBuffer, ShaderStage::Vertex);
		layout.bindings.emplace_back(16, DescriptorType::UniformBufferDynamic, ShaderStage::Vertex | ShaderStage::Fragment | tessellation);
		layout.bindings.emplace_back(17, DescriptorType::CombinedImageSampler, ShaderStage::Vertex | ShaderStage::Fragment | tessellation);
		s.drawLayout = rhi->createDescriptorSetLayout(layout);
		s.gBufferPass = rhi->createRenderPass(gBufferPassDesc(true));
		GraphicsPipelineDesc desc;
		desc.layout.bindings.emplace_back(0, static_cast<uint32_t>(sizeof(Vertex)), VertexInputRate::PerVertex);
		desc.layout.attributes.emplace_back(0, 0, VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, position)), false);
		desc.layout.attributes.emplace_back(1, 0, VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, normal)), false);
		desc.layout.attributes.emplace_back(2, 0, VertexFormat::Float3, static_cast<uint32_t>(offsetof(Vertex, uv)), false);
		desc.layout.attributes.emplace_back(3, 0, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Vertex, foot)), false);
		desc.topology = PrimitiveTopology::Triangles;
		desc.cullMode = CullMode::None;
		desc.depthStencilState.depthTest = true;
		desc.depthStencilState.depthWrite = true;
		desc.depthStencilState.depthCompareOp = CompareOp::Greater;
		desc.descriptorSetLayouts = { s.drawLayout };
		user.extend(desc);
		desc.pushConstantSize = sizeof(SfeScatterDraw);
		desc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment;
		desc.shaders.vertex = keep(s.shaders, rhi->loadShader(ShaderStage::Vertex, "shaders/scatter.vs"));
		desc.shaders.fragment = keep(s.shaders, rhi->loadShader(ShaderStage::Fragment, "shaders/scatter.fs"));
		desc.renderPass = s.gBufferPass;
		s.pipeline = rhi->createGraphicsPipeline(desc);
		// A solid shape's with a relief: each triangle a patch cut and moved by it; its push block read by the
		// tessellation as well.
		auto reliefDesc = desc;
		reliefDesc.shaders.tessControl = keep(s.shaders, rhi->loadShader(ShaderStage::TessControl, "shaders/scatter_relief.tesc"));
		reliefDesc.shaders.tessEval = keep(s.shaders, rhi->loadShader(ShaderStage::TessEval, "shaders/scatter_relief.tese"));
		reliefDesc.patchControlPoints = 3;
		reliefDesc.pushConstantStages = ShaderStage::Vertex | ShaderStage::Fragment | tessellation;
		const bool tessellated = reliefDesc.shaders.tessControl && reliefDesc.shaders.tessEval;
		if (tessellated) {
			s.reliefPipeline = rhi->createGraphicsPipeline(reliefDesc);
		}
		RenderPassDesc shadowDesc;
		shadowDesc.hasDepthStencil = true;
		shadowDesc.depthAttachment.loadOp = AttachmentLoadOp::Load;
		shadowDesc.depthAttachment.storeOp = AttachmentStoreOp::Store;
		shadowDesc.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32;
		s.shadowPass = rhi->createRenderPass(shadowDesc);
		desc.renderPass = s.shadowPass;
		desc.shaders.fragment = keep(s.shaders, rhi->loadShader(ShaderStage::Fragment, "shaders/scatter_shadow.fs"));
		desc.depthStencilState.depthCompareOp = CompareOp::Less; // its own depth, the usual way round
		s.shadowPipeline = rhi->createGraphicsPipeline(desc);
		if (tessellated) {
			reliefDesc.renderPass = s.shadowPass;
			reliefDesc.shaders.fragment = desc.shaders.fragment;
			reliefDesc.depthStencilState.depthCompareOp = CompareOp::Less;
			s.reliefShadowPipeline = rhi->createGraphicsPipeline(reliefDesc);
		}
	}
	s.slotsInFlight.resize(slots);
	for (auto& slot : s.slotsInFlight) {
		slot.cullSet = rhi->allocateDescriptorSet(s.cullLayout);
		slot.placeSet = rhi->allocateDescriptorSet(s.placeLayout);
		slot.poseSet = rhi->allocateDescriptorSet(s.poseLayout);
		slot.drawSet = rhi->allocateDescriptorSet(s.drawLayout);
		BufferDesc readback;
		readback.size = kStats * sizeof(uint32_t);
		readback.usage = BufferUsage::Storage;
		readback.cpuAccess = CpuAccess::Read;
		readback.debugName = "Scatter sort numbers";
		slot.readback = rhi->createBuffer(readback);
		BufferDesc commands;
		commands.size = (kListCounts + 5 * s.shapes.size() * (kRunLevels + kCullCascades * kLevels)) * sizeof(uint32_t);
		commands.usage = BufferUsage::Storage | BufferUsage::Indirect;
		commands.cpuAccess = CpuAccess::None;
		commands.debugName = "Scatter draws";
		commands.always = "what is scattered on the ground is drawn from it every frame";
		slot.commands = rhi->createBuffer(commands);
	}
	s.skyline.assign(kSkylineBins, 0.f);
	s.skylineEye.assign(kSkylineBins, { 1e9f, 1e9f, 1e9f });
	s.farCells.resize(kSkylineBins);
	s.farByShape.resize(s.shapes.size());
}

void ScatterPass::init(SystemsModule::RenderData& renderDataHandle) {
	auto& s = *mState;
	s.cascadeList.fill(-1);
	Scatter::taken(true);
	if (Scatter::layers().empty()) {
		return;
	}

	// The field: the world's as it is now, and each scene's loaded after with one.
	s.takeScene(nullptr);
	PropertiesModule::onSceneLoaded(this, [this](const PropertiesModule::SceneLoaded& scene) { mState->takeScene(&scene.entities); },
		PropertiesModule::ToldOn::Device);
	Ground::onRelaid(mState.get(), [state = mState.get()](const Ground::Relaid& relaid) {
		std::lock_guard lock(state->relaidMutex);
		state->relaid.push_back(relaid);
	});

	// What the last frame drew, by a command and in a panel (F1); its GPU time is the profiler's pass of this entry's
	// name (F2), the things' shadows in the shadow pass's.
	static bool told = false;
	if (!told) {
		told = true;
		SFE::RuntimeBridge::RuntimeBridge::instance()->addCommand("scatter",
			"What the scatter drew the last frame: its things by zone (every card, the biggest cards, the fewest, thinned, shrinking away, "
			"far on the skyline), their triangles, the chunks, the pool, the shadow cascades, each layer's distances, as JSON; "
			"{\"zones\": true|false} draws the things in their zone's colour (Scatter/zones).",
			[](const Json::Value& args) -> std::string {
				if (args.isObject() && args.isMember("zones")) {
					Scatter::showZones(args["zones"].asBool());
				}
				Json::StreamWriterBuilder writer;
				writer["indentation"] = "";
				return Json::writeString(writer, gStats.json());
			});
		SFE::DebugPanels::add("World", "Scatter", [] {
			bool zones = Scatter::numbers().zones;
			if (ImGui::Checkbox("Zones in colour", &zones)) {
				Scatter::showZones(zones);
			}
			ImGui::TextUnformatted(gStats.text().c_str());
			ImGui::TextDisabled("GPU: the profiler's pass Scatter (F2)");
		}, { 380.f, 260.f });
	}
}

void ScatterPass::State::takeScene(const std::vector<ecss::EntityId>* only) {
	auto& registry = ECSHandler::registry();
	ecss::EntityId source = ecss::INVALID_ID;
	const auto fits = [&](const ecss::EntityId id) {
		return registry.pinComponent<const ScatterComponent>(id) && registry.pinComponent<const ComponentsModule::HeightfieldComponent>(id)
			&& registry.pinComponent<const TransformComponent>(id);
	};
	if (only) {
		for (const auto id : *only) {
			if (fits(id)) {
				source = id;
				break;
			}
		}
	}
	else {
		for (const auto& [id, scatter, heightfield, transform] : registry.view<const ScatterComponent, const ComponentsModule::HeightfieldComponent,
			const TransformComponent>()) {
			if (scatter && heightfield && transform) {
				source = id;
				break;
			}
		}
	}
	// A scene with a field replaces the one held; one without leaves it as it is.
	const bool found = source != ecss::INVALID_ID;
	if (enabled && found) {
		releaseScene();
	}
	if (!found) {
		return;
	}
	if (!made) {
		Engine::instance()->rhi()->makeTogether([this] { make(); });
	}
	if (shapes.empty()) {
		return;
	}
	uint64_t layerBits = ~0ull;
	{
		const auto scatter = registry.pinComponent<const ScatterComponent>(source);
		const auto heightfield = registry.pinComponent<const ComponentsModule::HeightfieldComponent>(source);
		const auto transform = registry.pinComponent<const TransformComponent>(source);
		if (!scatter || !heightfield || !transform || !heightfield->heights) {
			return;
		}
		layerBits = scatter->layers;
		field = *heightfield;
		fieldOf = source;
		const auto pos = transform->getPos();
		fieldPos[0] = pos.x;
		fieldPos[1] = pos.y;
		fieldPos[2] = pos.z;
	}
	for (size_t l = 0; l < layers.size(); ++l) {
		layers[l].on = l < 64 && ((layerBits >> l) & 1ull) != 0;
	}
	const auto& h = *field.heights;
	const auto side = static_cast<uint32_t>((std::max)(field.samples, 2));
	if (h.size() < static_cast<size_t>(side) * side) {
		return;
	}
	const float step = field.size / static_cast<float>(side - 1);
	minHeight = h.front();
	maxHeight = h.front();
	block = {};
	block.field[0] = fieldPos[0];
	block.field[1] = fieldPos[1];
	block.field[2] = fieldPos[2];
	block.field[3] = field.size;
	block.grid[0] = static_cast<float>(side);
	block.grid[1] = step;
	bandSide = (std::max)(1, static_cast<int>(std::ceil(field.size / kBandCell)));
	bandMin.assign(static_cast<size_t>(bandSide) * bandSide, std::numeric_limits<float>::max());
	bandMax.assign(bandMin.size(), std::numeric_limits<float>::lowest());
	widenBands(h, 0, 0, static_cast<int>(side) - 1, static_cast<int>(side) - 1);
	// And the cells given finer (HeightfieldFine), which may stand over or under their corners.
	if (field.fine && field.fine->per > 0 && field.fine->cells.size() >= static_cast<size_t>(side - 1) * (side - 1)) {
		const auto& fine = *field.fine;
		const size_t square = static_cast<size_t>(fine.per + 1) * static_cast<size_t>(fine.per + 1);
		for (uint32_t j = 0; j + 1 < side; ++j) {
			for (uint32_t i = 0; i + 1 < side; ++i) {
				const int32_t its = fine.cells[static_cast<size_t>(j) * (side - 1) + i];
				if (its < 0 || (static_cast<size_t>(its) + 1) * square > fine.heights.size()) {
					continue;
				}
				const auto from = fine.heights.begin() + static_cast<std::ptrdiff_t>(static_cast<size_t>(its) * square);
				const auto [low, high] = std::minmax_element(from, from + static_cast<std::ptrdiff_t>(square));
				const int bx = (std::min)(bandSide - 1, static_cast<int>(static_cast<float>(i) * step / kBandCell));
				const int bz = (std::min)(bandSide - 1, static_cast<int>(static_cast<float>(j) * step / kBandCell));
				const size_t band = static_cast<size_t>(bz) * bandSide + bx;
				bandMin[band] = (std::min)(bandMin[band], *low);
				bandMax[band] = (std::max)(bandMax[band], *high);
				block.grid[2] = minHeight = (std::min)(minHeight, *low);
				block.grid[3] = maxHeight = (std::max)(maxHeight, *high);
			}
		}
	}
	heights = AssetsModule::heightfieldHeightsTexture(field);
	auto* rhi = Engine::instance()->rhi();
	mapSize = 256;
	while (mapSize < kMaxMapSize && static_cast<float>(mapSize) < field.size * kMapTexelsPerMetre) {
		mapSize *= 2;
	}
	TextureDesc mapDesc;
	mapDesc.width = mapSize;
	mapDesc.height = mapSize;
	mapDesc.format = TextureFormat::RGBA8;
	mapDesc.usage = TextureUsage::Sampled | TextureUsage::ColorAttachment;
	mapDesc.debugName = "Scatter map";
	mapDesc.always = "what is scattered on the ground is laid by it as the camera goes";
	map = rhi->createTexture(mapDesc);
	FramebufferDesc fb;
	fb.width = mapSize;
	fb.height = mapSize;
	fb.renderPass = mapPass;
	fb.colorAttachments = { { map } };
	mapFbo = rhi->createFramebuffer(fb);
	enabled = heights.id != 0;
}

void ScatterPass::State::widenBands(const std::vector<float>& from, const int x0, const int z0, const int x1, const int z1) {
	const int side = field.samples;
	const float step = field.size / static_cast<float>((std::max)(side - 1, 1));
	for (int j = z0; j <= z1; ++j) {
		for (int i = x0; i <= x1; ++i) {
			const int bx = (std::min)(bandSide - 1, static_cast<int>(static_cast<float>(i) * step / kBandCell));
			const int bz = (std::min)(bandSide - 1, static_cast<int>(static_cast<float>(j) * step / kBandCell));
			const size_t band = static_cast<size_t>(bz) * bandSide + bx;
			const float height = from[static_cast<size_t>(j) * side + i];
			bandMin[band] = (std::min)(bandMin[band], height);
			bandMax[band] = (std::max)(bandMax[band], height);
			minHeight = (std::min)(minHeight, height);
			maxHeight = (std::max)(maxHeight, height);
		}
	}
	block.grid[2] = minHeight;
	block.grid[3] = maxHeight;
}

void ScatterPass::State::takeRelaid() {
	std::vector<Ground::Relaid> given;
	{
		std::lock_guard lock(relaidMutex);
		given.swap(relaid);
	}
	for (const auto& one : given) {
		if (one.entity != fieldOf || !one.now || one.samples != field.samples) {
			continue;
		}
		// The skyline's work reads the heights.
		waitSkyline();
		field.heights = one.now;
		widenBands(*one.now, one.x, one.z, one.x + one.width - 1, one.z + one.depth - 1);
		// Whatever is placed there stands at the height it was placed at: forgotten, and placed again as any chunk that comes near.
		const auto square = one.square();
		for (auto it = chunks.begin(); it != chunks.end();) {
			const auto key = (it++)->first;
			const float ox = static_cast<float>(keyX(key)) * kChunk;
			const float oz = static_cast<float>(keyZ(key)) * kChunk;
			if (ox <= square.z && ox + kChunk >= square.x && oz <= square.w && oz + kChunk >= square.y) {
				forgetChunk(key);
			}
		}
	}
}

void ScatterPass::State::releaseScene() {
	// The skyline's work reads the field's heights and the map: over before they go. The line itself was this field's.
	waitSkyline();
	skylineEye.assign(kSkylineBins, { 1e9f, 1e9f, 1e9f });
	for (auto& cells : farCells) {
		cells.clear();
	}
	auto* rhi = Engine::instance()->rhi();
	// The map and its framebuffer may be named by frames still on the GPU; a framebuffer goes at once.
	rhi->waitIdle();
	if (mapFbo) {
		rhi->destroyFramebuffer(mapFbo);
	}
	if (map) {
		rhi->destroyTexture(map);
	}
	mapFbo = {};
	map = {};
	mapSize = 0;
	mapBaked = false;
	framesSinceBake = 0;
	mapTexels.clear();
	mapSide = 0;
	// Every slot free again: the chunks forgotten, the pool kept for the next field.
	chunks.clear();
	placeQueue.clear();
	limbo.clear();
	freeByRoom.clear();
	for (uint32_t id = 0; id < slots.size(); ++id) {
		freeByRoom[slots[id].room].push_back(id);
	}
	footprints.clear();
	// The heights are the engine's asset, kept for the process.
	heights = {};
	field = {};
	fieldOf = ecss::INVALID_ID;
	bandSide = 0;
	bandMin.clear();
	bandMax.clear();
	enabled = false;
}

void ScatterPass::State::findProps() {
	propsNow.clear();
	for (const auto& [id, model, matrix] : ECSHandler::registry().view<const ComponentsModule::ModelComponent, const ComponentsModule::TransformMatComp>()) {
		if (!model || !matrix || !model->collider || model->getModel().meshes.empty()) {
			continue;
		}
		// Mesh by mesh: what is hollow, made of parts, keeps the things off its parts and not off all the box round them.
		for (const auto* mesh : model->getModel().meshes) {
			Math::Vec3 lo;
			Math::Vec3 hi;
			for (int i = 0; i < 3; ++i) {
				lo[i] = mesh->aabb.center[i] - mesh->aabb.extents[i];
				hi[i] = mesh->aabb.center[i] + mesh->aabb.extents[i];
			}
			// Its box's corners laid on the ground, scale, turn and all, and the rectangle round them along the model's axis
			// that lies flattest: a side of the box taken alone lies along nothing where the box is flat across it (a sign's
			// board, a dial's figure) or where the model's turn stands it on end, and a footprint along nothing held every
			// point across it, a strip of bare ground through the whole field.
			const auto& m = matrix->mTransform;
			float onGround[8][2];
			for (int c = 0; c < 8; ++c) {
				const Math::Vec3 corner{ (c & 1) ? hi.x : lo.x, (c & 2) ? hi.y : lo.y, (c & 4) ? hi.z : lo.z };
				const Math::Vec3 at = Math::Vec3(m[3]) + Math::Vec3(m[0]) * corner.x + Math::Vec3(m[1]) * corner.y + Math::Vec3(m[2]) * corner.z;
				onGround[c][0] = at.x;
				onGround[c][1] = at.z;
			}
			float axis[2] = { 1.f, 0.f };
			float flattest = 0.f;
			for (int a = 0; a < 3; ++a) {
				const Math::Vec3 side(m[a]);
				const float length = std::hypot(side.x, side.z);
				if (length > flattest) {
					flattest = length;
					axis[0] = side.x / length;
					axis[1] = side.z / length;
				}
			}
			const float across[2] = { -axis[1], axis[0] };
			float lowAlong = 1e30f;
			float highAlong = -1e30f;
			float lowAcross = 1e30f;
			float highAcross = -1e30f;
			for (const auto& point : onGround) {
				const float along = point[0] * axis[0] + point[1] * axis[1];
				const float side = point[0] * across[0] + point[1] * across[1];
				lowAlong = (std::min)(lowAlong, along);
				highAlong = (std::max)(highAlong, along);
				lowAcross = (std::min)(lowAcross, side);
				highAcross = (std::max)(highAcross, side);
			}
			const float midAlong = (lowAlong + highAlong) * 0.5f;
			const float midAcross = (lowAcross + highAcross) * 0.5f;
			Footprint footprint;
			footprint.x = axis[0] * midAlong + across[0] * midAcross;
			footprint.z = axis[1] * midAlong + across[1] * midAcross;
			footprint.alongX[0] = axis[0];
			footprint.alongX[1] = axis[1];
			footprint.alongZ[0] = across[0];
			footprint.alongZ[1] = across[1];
			footprint.half[0] = (highAlong - lowAlong) * 0.5f + kPropMargin;
			footprint.half[1] = (highAcross - lowAcross) * 0.5f + kPropMargin;
			propsNow.push_back(footprint);
		}
	}
}

void ScatterPass::State::watchProps() {
	if (propsNow == footprints) {
		return;
	}
	// The chunks under the props that moved, came or went placed anew, of every layer; all of them if the props are not
	// the same ones.
	const auto forget = [&](const Footprint& footprint) {
		const float reach = std::hypot(footprint.half[0], footprint.half[1]);
		const auto chunk = [](const float at) { return static_cast<int>(std::floor(at / kChunk)); };
		for (uint32_t l = 0; l < layers.size(); ++l) {
			for (int cz = chunk(footprint.z - reach); cz <= chunk(footprint.z + reach); ++cz) {
				for (int cx = chunk(footprint.x - reach); cx <= chunk(footprint.x + reach); ++cx) {
					forgetChunk(chunkKey(l, cx, cz));
				}
			}
		}
	};
	if (propsNow.size() != footprints.size()) {
		while (!chunks.empty()) {
			forgetChunk(chunks.begin()->first);
		}
	}
	else {
		for (size_t i = 0; i < propsNow.size(); ++i) {
			if (!(propsNow[i] == footprints[i])) {
				forget(footprints[i]);
				forget(propsNow[i]);
			}
		}
	}
	footprints = propsNow;
}

void ScatterPass::State::forgetChunk(const uint64_t key) {
	const auto found = chunks.find(key);
	if (found == chunks.end()) {
		return;
	}
	// Its slot taken again once the frames that may still read it are done.
	if (found->second.slot != kNoSlot) {
		limbo.push_back({ found->second.slot, frame + Engine::instance()->rhi()->framesInFlight() + 1 });
	}
	chunks.erase(found);
}

void ScatterPass::State::growPool(const uint32_t things) {
	auto* rhi = Engine::instance()->rhi();
	const uint32_t room = (std::max)(things, poolRoom + poolRoom / 2 + 4096);
	BufferDesc desc;
	desc.size = static_cast<size_t>(room) * sizeof(SfeScatterPlaced);
	desc.usage = BufferUsage::Storage;
	desc.cpuAccess = CpuAccess::None;
	desc.debugName = "Scatter pool";
	desc.always = "what is scattered on the ground is drawn from it every frame";
	const auto grown = rhi->createBuffer(desc);
	if (pool) {
		copies.push_back({ pool, grown, static_cast<size_t>(poolRoom) * sizeof(SfeScatterPlaced) });
	}
	pool = grown;
	poolRoom = room;
}

void ScatterPass::State::growCounts(const uint32_t wanted) {
	auto* rhi = Engine::instance()->rhi();
	const uint32_t room = (std::max)(wanted, countsRoom + countsRoom / 2 + 256);
	const std::vector<uint32_t> zeros(static_cast<size_t>(room) * kCountWords, 0u);
	BufferDesc desc;
	desc.size = zeros.size() * sizeof(uint32_t);
	desc.usage = BufferUsage::Storage;
	desc.cpuAccess = CpuAccess::None;
	desc.debugName = "Scatter slot counts";
	desc.always = "what is scattered on the ground is drawn from it every frame";
	const auto grown = rhi->createBuffer(desc, zeros.data());
	if (counts) {
		copies.push_back({ counts, grown, static_cast<size_t>(countsRoom) * kCountWords * sizeof(uint32_t) });
	}
	counts = grown;
	countsRoom = room;
}

uint32_t ScatterPass::State::takeSlot(const uint32_t room) {
	auto& free = freeByRoom[room];
	if (!free.empty()) {
		const uint32_t id = free.back();
		free.pop_back();
		return id;
	}
	const auto id = static_cast<uint32_t>(slots.size());
	slots.push_back({ poolUsed, room });
	poolUsed += room;
	if (poolUsed > poolRoom) {
		growPool(poolUsed);
	}
	if (slots.size() > countsRoom) {
		growCounts(static_cast<uint32_t>(slots.size()));
	}
	return id;
}

std::array<float, 4> ScatterPass::State::mapAt(const float localX, const float localZ) const {
	if (mapSide <= 0) {
		return {};
	}
	// Going between the four texels round the point, as sfeScatterMap (scatter_place.cs) reads it.
	const float half = field.size * 0.5f;
	const float side = static_cast<float>(mapSide);
	const float atX = (localX + half) / field.size * side - 0.5f;
	const float atY = (1.f - (localZ + half) / field.size) * side - 0.5f;
	const float lowX = std::floor(atX);
	const float lowY = std::floor(atY);
	const float fx = atX - lowX;
	const float fy = atY - lowY;
	const auto texel = [&](const float x, const float y) {
		const int tx = std::clamp(static_cast<int>(x), 0, mapSide - 1);
		const int ty = std::clamp(static_cast<int>(y), 0, mapSide - 1);
		return &mapTexels[(static_cast<size_t>(ty) * mapSide + tx) * 4];
	};
	const auto* a = texel(lowX, lowY);
	const auto* b = texel(lowX + 1.f, lowY);
	const auto* c = texel(lowX, lowY + 1.f);
	const auto* d = texel(lowX + 1.f, lowY + 1.f);
	std::array<float, 4> out{};
	for (int i = 0; i < 4; ++i) {
		const float top = static_cast<float>(a[i]) + (static_cast<float>(b[i]) - static_cast<float>(a[i])) * fx;
		const float bottom = static_cast<float>(c[i]) + (static_cast<float>(d[i]) - static_cast<float>(c[i])) * fx;
		out[i] = (top + (bottom - top) * fy) / 255.f;
	}
	return out;
}

float ScatterPass::State::groundAt(const float localX, const float localZ) const {
	return AssetsModule::heightfieldHeight(*field.heights, field.samples, field.size, localX, localZ, nullptr, nullptr);
}

bool ScatterPass::State::layerGrowsIn(const uint32_t layer, const int cx, const int cz) const {
	const uint32_t mask = layers[layer].decl.grows & 0xfu;
	if (mask == 0) {
		return true;
	}
	// Any texel of the map over the chunk, and one more round it, with one of the layer's channels.
	const float half = field.size * 0.5f;
	const float texel = field.size / static_cast<float>(mapSide);
	const float x0 = static_cast<float>(cx) * kChunk - fieldPos[0] + half;
	const float z0 = static_cast<float>(cz) * kChunk - fieldPos[2] + half;
	const int tx0 = std::clamp(static_cast<int>(std::floor(x0 / texel)) - 1, 0, mapSide - 1);
	const int tx1 = std::clamp(static_cast<int>(std::floor((x0 + kChunk) / texel)) + 1, 0, mapSide - 1);
	const int tz0 = std::clamp(static_cast<int>(std::floor(z0 / texel)) - 1, 0, mapSide - 1);
	const int tz1 = std::clamp(static_cast<int>(std::floor((z0 + kChunk) / texel)) + 1, 0, mapSide - 1);
	for (int tz = tz0; tz <= tz1; ++tz) {
		const size_t row = static_cast<size_t>(mapSide - 1 - tz) * mapSide;
		for (int tx = tx0; tx <= tx1; ++tx) {
			const auto* t = &mapTexels[(row + tx) * 4];
			for (uint32_t c = 0; c < 4; ++c) {
				if (((mask >> c) & 1u) != 0 && t[c] > 0) {
					return true;
				}
			}
		}
	}
	return false;
}

void ScatterPass::gather(SystemsModule::RenderData&) {
	auto& s = *mState;
	if (s.enabled && !s.shapes.empty()) {
		s.findProps();
	}
}

void ScatterPass::prepare(SystemsModule::RenderData& renderDataHandle) {
	FUNCTION_BENCHMARK;
	auto& s = *mState;
	s.ready = false;
	s.culled = false;
	s.blockAlloc = {};
	const auto started = std::chrono::steady_clock::now();
	struct Timed {
		std::chrono::steady_clock::time_point from;
		~Timed() { gStats.prepareMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - from).count(); }
	} timed{ started };
	gStats = {};
	// What is left, told as the frame's prepare ends, whichever way: none when it places nothing.
	struct Told {
		State& s;
		uint32_t left = 0;
		~Told() {
			s.left.store(left);
			s.leftOn.store(SFE::Pending::drawn());
		}
	} told{ s };
	const float ppu = LodRule::sfeLodPixelsPerUnit(renderDataHandle.current.projection[1][1]);
	Scatter::screen(ppu);
	static bool& drawn = Params::value("Scatter", "drawn", true, { .help = "Whether the scattered things (grass, stones) are placed "
		"and drawn at all: off, the bare ground, as to spare the GPU." });
	if (!drawn || !s.enabled || s.shapes.empty() || !s.placePipeline || !s.cullPipeline || !s.posePipeline) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	const auto camera = renderDataHandle.mCameraPos;
	const auto numbers = Scatter::numbers();
	s.takeRelaid();
	s.block.eye[0] = camera.x;
	s.block.eye[1] = camera.y;
	s.block.eye[2] = camera.z;
	s.block.eye[3] = ppu;
	s.blockAlloc = rhi->allocTransient(s.block);
	s.cameraMatrices = renderDataHandle.cameraMatricesUBO;

	// The layers' spacings tuned, or the application's rules: placed anew, and the map baked again, for its hook reads the
	// application's frame data as the grow hook does (one that takes the field after the pass baked its map has it baked
	// with what it hands over by asking for this). The skyline's march reads the map: over before it goes.
	if (const auto changes = Scatter::changes(); changes != s.changesSeen) {
		s.changesSeen = changes;
		s.waitSkyline();
		s.mapBaked = false;
		s.framesSinceBake = 0;
		s.mapTexels.clear();
		s.mapSide = 0;
		const auto declared = Scatter::layers();
		for (size_t l = 0; l < s.layers.size() && l < declared.size(); ++l) {
			s.layers[l].decl.spacing = declared[l].spacing;
			s.layers[l].cells = (std::max)(1, static_cast<int>(kChunk / declared[l].spacing));
		}
		// The layers' rows as scatter_place.cs reads them: their cells.
		std::vector<uint32_t> words{ static_cast<uint32_t>(s.layers.size()), 0u, 0u, 0u };
		for (uint32_t l = 0; l < s.layers.size(); ++l) {
			const auto& layer = s.layers[l];
			const float spacing = kChunk / static_cast<float>(layer.cells);
			words.insert(words.end(), { std::bit_cast<uint32_t>(spacing), std::bit_cast<uint32_t>(static_cast<float>(layer.cells)), layer.decl.perCell,
				std::bit_cast<uint32_t>(layer.leastSize) });
			words.insert(words.end(), { layer.firstKind, static_cast<uint32_t>(layer.decl.kinds.size()), l, 0u });
		}
		rhi->updateBuffer(s.layerTable, 0, words.size() * sizeof(uint32_t), words.data());
		while (!s.chunks.empty()) {
			s.forgetChunk(s.chunks.begin()->first);
		}
	}
	// The map is baked in the first frame's list; a few frames on it is there to read.
	if (s.mapTexels.empty()) {
		if (!s.mapBaked || ++s.framesSinceBake <= rhi->framesInFlight() + 1) {
			return;
		}
		int width = 0;
		int height = 0;
		if (!rhi->readbackTexture(s.map, s.mapTexels, width, height) || width != height || width == 0) {
			s.mapTexels.clear();
			return;
		}
		s.mapSide = width;
	}

	// Each layer's distances on this screen: the reach of its farthest-reaching kind, where its least starts to thin.
	gStats.layers.resize(s.layers.size());
	for (uint32_t l = 0; l < s.layers.size(); ++l) {
		auto& layer = s.layers[l];
		layer.reach = 0.f;
		for (uint32_t k = layer.firstKind; k < layer.firstKind + layer.decl.kinds.size(); ++k) {
			const auto& decl = layer.decl.kinds[k - layer.firstKind];
			if (s.kinds[k].models > 0) {
				layer.reach = (std::max)(layer.reach, Rules::metresAt(s.kinds[k].size * decl.stands, ppu, numbers.reachPixels));
			}
		}
		layer.full = Rules::wholeTo(layer.leastSize, layer.reach, layer.decl.tiles, ppu, numbers.fullPixels);
		layer.fadeFrom = layer.reach * numbers.fadeFrom;
		gStats.layers[l] = { (std::min)(layer.full, layer.reach), layer.fadeFrom, layer.reach };
	}

	++s.frame;
	// A chunk queued last frame whose placement never went into a list (no sort ran) gives its slot back untouched.
	for (const uint64_t key : s.placeQueue) {
		if (auto found = s.chunks.find(key); found != s.chunks.end() && found->second.slot != kNoSlot) {
			s.freeByRoom[s.slots[found->second.slot].room].push_back(found->second.slot);
			found->second.slot = kNoSlot;
			found->second.queued = false;
		}
	}
	s.placeQueue.clear();
	{
		SFE_PROFILE_ZONE("Scatter props");
		s.watchProps();
	}
	// The ones well out of reach forgotten; the slots let go long enough taken again.
	for (auto it = s.chunks.begin(); it != s.chunks.end();) {
		const auto& layer = s.layers[keyLayer(it->first)];
		const float ox = static_cast<float>(keyX(it->first)) * kChunk;
		const float oz = static_cast<float>(keyZ(it->first)) * kChunk;
		const float nearX = std::clamp(camera.x, ox, ox + kChunk) - camera.x;
		const float nearZ = std::clamp(camera.z, oz, oz + kChunk) - camera.z;
		const float keep = layer.reach + kChunk;
		const uint64_t key = it->first;
		++it;
		if (!layer.on || nearX * nearX + nearZ * nearZ > keep * keep) {
			s.forgetChunk(key);
		}
	}
	std::erase_if(s.limbo, [&](const std::pair<uint32_t, uint64_t>& waiting) {
		if (waiting.second > s.frame) {
			return false;
		}
		s.freeByRoom[s.slots[waiting.first].room].push_back(waiting.first);
		return true;
	});

	const auto& frustum = renderDataHandle.mCamFrustum;
	s.drawn.clear();
	const float halfField = s.field.size * 0.5f;
	const auto draw = [&](const State::Chunk& chunk, const uint32_t layer, const int cx, const int cz) {
		const float ox = static_cast<float>(cx) * kChunk;
		const float oz = static_cast<float>(cz) * kChunk;
		// Wide enough for its things' shadows: the drawn things are also the shadow casters, and a low sun lays a
		// shadow a few metres out, into view from a chunk just out of it.
		const Math::Vec3 centre{ ox + kChunk * 0.5f, (chunk.low + chunk.high) * 0.5f, oz + kChunk * 0.5f };
		const Math::Vec3 extents{ kChunk * 0.5f + kShadowReach, (chunk.high - chunk.low) * 0.5f, kChunk * 0.5f + kShadowReach };
		if (!FrustumModule::AABB::isOnFrustum(frustum, centre, extents)) {
			return;
		}
		const auto& slot = s.slots[chunk.slot];
		s.drawn.push_back({ slot.first, slot.room, chunk.slot, layer, chunk.count == kUnknownCount ? slot.room : chunk.count, { centre.x, centre.y, centre.z, extents.x, extents.y, extents.z } });
		++gStats.chunksDrawn;
	};
	struct Waiting {
		float distance = 0.f;
		uint64_t key = 0;
	};
	std::vector<Waiting> waiting;
	size_t unread = 0; // placed, drawn as their room till their counts are read back
	for (uint32_t l = 0; l < s.layers.size(); ++l) {
		const auto& layer = s.layers[l];
		if (!layer.on || layer.reach <= 0.f) {
			continue;
		}
		const float reach2 = layer.reach * layer.reach;
		const int x0 = static_cast<int>(std::floor((camera.x - layer.reach) / kChunk));
		const int x1 = static_cast<int>(std::floor((camera.x + layer.reach) / kChunk));
		const int z0 = static_cast<int>(std::floor((camera.z - layer.reach) / kChunk));
		const int z1 = static_cast<int>(std::floor((camera.z + layer.reach) / kChunk));
		for (int cz = z0; cz <= z1; ++cz) {
			for (int cx = x0; cx <= x1; ++cx) {
				const float ox = static_cast<float>(cx) * kChunk;
				const float oz = static_cast<float>(cz) * kChunk;
				// Off the field: nothing grows there.
				if (ox + kChunk <= s.fieldPos[0] - halfField || ox >= s.fieldPos[0] + halfField || oz + kChunk <= s.fieldPos[2] - halfField
					|| oz >= s.fieldPos[2] + halfField) {
					continue;
				}
				const float nearX = std::clamp(camera.x, ox, ox + kChunk) - camera.x;
				const float nearZ = std::clamp(camera.z, oz, oz + kChunk) - camera.z;
				const float near2 = nearX * nearX + nearZ * nearZ;
				if (near2 > reach2) {
					continue;
				}
				const uint64_t key = chunkKey(l, cx, cz);
				auto [it, added] = s.chunks.try_emplace(key);
				auto& chunk = it->second;
				if (added) {
					chunk.grows = s.layerGrowsIn(l, cx, cz);
					// Till its things are read back: the field's lowest and highest under it, and as tall again as its
					// tallest grown, and a few metres over for what stands over the ground (on water).
					const float localX = ox - (s.fieldPos[0] - halfField);
					const float localZ = oz - (s.fieldPos[2] - halfField);
					const int bx0 = std::clamp(static_cast<int>(std::floor(localX / kBandCell)), 0, s.bandSide - 1);
					const int bx1 = std::clamp(static_cast<int>(std::floor((localX + kChunk) / kBandCell)), 0, s.bandSide - 1);
					const int bz0 = std::clamp(static_cast<int>(std::floor(localZ / kBandCell)), 0, s.bandSide - 1);
					const int bz1 = std::clamp(static_cast<int>(std::floor((localZ + kChunk) / kBandCell)), 0, s.bandSide - 1);
					float low = std::numeric_limits<float>::max();
					float high = std::numeric_limits<float>::lowest();
					for (int bz = bz0; bz <= bz1; ++bz) {
						for (int bx = bx0; bx <= bx1; ++bx) {
							low = (std::min)(low, s.bandMin[static_cast<size_t>(bz) * s.bandSide + bx]);
							high = (std::max)(high, s.bandMax[static_cast<size_t>(bz) * s.bandSide + bx]);
						}
					}
					chunk.low = s.fieldPos[1] + low - 1.f;
					chunk.high = s.fieldPos[1] + high + 3.f + 2.f * layer.tallest;
				}
				if (!chunk.grows) {
					continue;
				}
				// Its band by how near it is: placed anew when it comes nearer than its band keeps for, or goes two
				// bands further off (once is the band's edge, wavering).
				const int band = Rules::band(std::sqrt(near2), layer.full);
				if (chunk.slot != kNoSlot && (band < chunk.band || band >= chunk.band + 2)) {
					s.limbo.push_back({ chunk.slot, s.frame + rhi->framesInFlight() + 1 });
					chunk.slot = kNoSlot;
					chunk.count = kUnknownCount;
				}
				if (chunk.slot == kNoSlot) {
					chunk.band = band;
					waiting.push_back({ near2, key });
				}
				else if (chunk.count != 0) {
					unread += chunk.count == kUnknownCount ? 1 : 0;
					draw(chunk, l, cx, cz);
				}
			}
		}
	}
	std::sort(waiting.begin(), waiting.end(), [](const Waiting& a, const Waiting& b) { return a.distance < b.distance; });
	const auto most = static_cast<size_t>(numbers.placePerFrame);
	for (const auto& each : waiting) {
		if (s.placeQueue.size() >= most) {
			break;
		}
		auto& chunk = s.chunks.at(each.key);
		const auto& layer = s.layers[keyLayer(each.key)];
		const auto room = static_cast<uint32_t>(std::ceil(static_cast<float>(layer.cells * layer.cells) * static_cast<float>(layer.decl.perCell)
			* Rules::bandRoom(chunk.band)));
		chunk.slot = s.takeSlot((std::max)(room, 1u));
		chunk.queued = true;
		chunk.count = kUnknownCount;
		chunk.serial = ++s.placeSerial;
		s.placeQueue.push_back(each.key);
		draw(chunk, keyLayer(each.key), keyX(each.key), keyZ(each.key));
	}
	gStats.chunksPlaced = static_cast<uint32_t>(s.placeQueue.size());
	gStats.chunksWaiting = static_cast<uint32_t>(waiting.size() - s.placeQueue.size());
	told.left = static_cast<uint32_t>(waiting.size() + unread);
	gStats.chunksHeld = static_cast<uint32_t>(s.chunks.size());
	gStats.poolThings = s.poolUsed;

	// The sort's numbers for the eye; cull adds the cascades'.
	{
		SfeScatterCullHead head{};
		head.eye[0] = camera.x;
		head.eye[1] = camera.y;
		head.eye[2] = camera.z;
		head.eye[3] = ppu;
		head.pixels[0] = numbers.reachPixels;
		head.pixels[1] = numbers.fullPixels;
		head.pixels[2] = numbers.cardsPixels;
		head.pixels[3] = numbers.fewestPixels;
		head.more[0] = numbers.fadeFrom;
		head.more[1] = (std::max)(renderDataHandle.current.wind.y, 0.f);
		head.more[2] = numbers.shadowTexels;
		head.more[3] = numbers.shadowSeen;
		head.shadowPixels[0] = numbers.shadowCardsTexels;
		head.shadowPixels[1] = numbers.shadowFewestTexels;
		head.shadowPixels[2] = numbers.shadowFullTexels;
		for (size_t i = 0; i < 6; ++i) {
			const auto& plane = frustum.*FrustumModule::kFrustumFaces[i];
			head.faces[i][0] = plane.normal.x;
			head.faces[i][1] = plane.normal.y;
			head.faces[i][2] = plane.normal.z;
			head.faces[i][3] = plane.distance;
		}
		head.counts[1] = static_cast<uint32_t>(s.shapes.size());
		head.counts[3] = numbers.zones ? 1u : 0u;
		s.head = head;
	}
	for (auto& list : s.farByShape) {
		list.clear();
	}
	if (numbers.farOn && s.skylineLayer >= 0 && s.layers[s.skylineLayer].on) {
		SFE_PROFILE_ZONE("Scatter skyline");
		s.silhouettes(renderDataHandle);
	}
	size_t farCount = 0;
	for (auto& list : s.farByShape) {
		if (numbers.zones) {
			for (auto& placed : list) {
				placed.more[1] += 10.f * static_cast<float>(ZoneFar);
			}
		}
		farCount += list.size();
	}
	s.ready = s.vertices && s.pool && (!s.drawn.empty() || farCount > 0 || !s.placeQueue.empty());
}

void ScatterPass::State::placeChunks(const CommandListHandle cmd) {
	if (placeQueue.empty()) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	auto& own = slotsInFlight[slot];
	const auto jobs = static_cast<uint32_t>(placeQueue.size());
	std::vector<uint8_t> place(4 * sizeof(uint32_t) + jobs * sizeof(SfeScatterJob));
	const uint32_t placeHead[4] = { jobs, std::bit_cast<uint32_t>(kChunk), 0u, 0u };
	std::memcpy(place.data(), placeHead, sizeof(placeHead));
	std::vector<uint32_t> footOf;
	uint32_t mostCells = 1;
	for (uint32_t j = 0; j < jobs; ++j) {
		const uint64_t key = placeQueue[j];
		const auto& chunk = chunks.at(key);
		const auto& layer = layers[keyLayer(key)];
		SfeScatterJob job{};
		job.chunk[0] = keyX(key);
		job.chunk[1] = keyZ(key);
		job.slot = chunk.slot;
		job.first = slots[chunk.slot].first;
		job.room = slots[chunk.slot].room;
		job.layer = keyLayer(key);
		job.band = static_cast<uint32_t>((std::max)(chunk.band, 0));
		job.footFirst = static_cast<uint32_t>(footOf.size());
		const float chunkX = static_cast<float>(job.chunk[0]) * kChunk;
		const float chunkZ = static_cast<float>(job.chunk[1]) * kChunk;
		for (uint32_t f = 0; f < footprints.size(); ++f) {
			const auto& footprint = footprints[f];
			const float reach = std::hypot(footprint.half[0], footprint.half[1]);
			if (footprint.x + reach > chunkX && footprint.x - reach < chunkX + kChunk && footprint.z + reach > chunkZ && footprint.z - reach < chunkZ + kChunk) {
				footOf.push_back(f);
			}
		}
		job.footCount = static_cast<uint32_t>(footOf.size()) - job.footFirst;
		mostCells = (std::max)(mostCells, static_cast<uint32_t>(layer.cells * layer.cells));
		std::memcpy(place.data() + 4 * sizeof(uint32_t) + j * sizeof(SfeScatterJob), &job, sizeof(job));
		own.placed.push_back({ key, chunk.serial });
	}
	std::vector<float> feet;
	for (const auto& footprint : footprints) {
		feet.insert(feet.end(), { footprint.x, footprint.z, footprint.alongX[0], footprint.alongX[1], footprint.alongZ[0], footprint.alongZ[1], footprint.half[0],
			footprint.half[1] });
	}
	feet.resize((std::max)(feet.size(), size_t{ 8 }), 0.f);
	footOf.resize((std::max)(footOf.size(), size_t{ 4 }), 0u);
	const auto ensure = [&](BufferHandle& buffer, size_t& room, const size_t bytes, const BufferUsage usage, const CpuAccess access, const char* name) {
		if (buffer && room >= bytes) {
			return;
		}
		if (buffer) {
			rhi->destroyBuffer(buffer);
		}
		room = bytes * 5 / 4 + 1024;
		BufferDesc desc;
		desc.size = room;
		desc.usage = usage;
		desc.cpuAccess = access;
		desc.debugName = name;
		desc.always = "what is scattered on the ground is drawn from it every frame";
		buffer = rhi->createBuffer(desc);
	};
	ensure(own.place, own.placeRoom, place.size(), BufferUsage::Storage, CpuAccess::Write, "Scatter placement jobs");
	ensure(own.feet, own.feetRoom, feet.size() * sizeof(float), BufferUsage::Storage, CpuAccess::Write, "Scatter placement footprints");
	ensure(own.footOf, own.footOfRoom, footOf.size() * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::Write, "Scatter placement footprints by job");
	// Not Storage: a host buffer is put in device memory if it is (VulkanRHI::createBuffer).
	ensure(own.countsBack, own.countsBackRoom, static_cast<size_t>(countsRoom) * kCountWords * sizeof(uint32_t), BufferUsage::None, CpuAccess::Read,
		"Scatter slot counts read back");
	rhi->updateBuffer(own.place, 0, place.size(), place.data());
	rhi->updateBuffer(own.feet, 0, feet.size() * sizeof(float), feet.data());
	rhi->updateBuffer(own.footOf, 0, footOf.size() * sizeof(uint32_t), footOf.data());
	rhi->updateDescriptorSets({
		{ .set = own.placeSet, .binding = 1, .buffers{ { modelTable } } },
		{ .set = own.placeSet, .binding = 2, .buffers{ { pool } } },
		{ .set = own.placeSet, .binding = 3, .buffers{ { own.place } } },
		{ .set = own.placeSet, .binding = 4, .buffers{ { layerTable } } },
		{ .set = own.placeSet, .binding = 5, .buffers{ { own.feet } } },
		{ .set = own.placeSet, .binding = 6, .buffers{ { own.footOf } } },
		{ .set = own.placeSet, .binding = 7, .buffers{ { counts } } },
		{ .set = own.placeSet, .binding = 16, .buffers{ { blockAlloc.buffer, 0, sizeof(SfeScatterBlock) } } },
		{ .set = own.placeSet, .binding = 17, .images{ { heights, nearest } } },
		{ .set = own.placeSet, .binding = 18, .images{ { map, nearest } } },
	});
	// What the frames before read of the pool and the counts done first; each job's slot emptied, then its cells grown;
	// the counts copied out for the CPU, the sort reading them after.
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute | PipelineStage::Transfer, PipelineStage::Compute,
		AccessMask::ShaderRead | AccessMask::ShaderWrite | AccessMask::TransferRead | AccessMask::TransferWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	rhi->cmdBindPipeline(cmd, placePipeline);
	rhi->cmdBindDescriptorSets(cmd, placePipeline, 0, &own.placeSet, 1, &blockAlloc.offset, 1);
	UserFrameSet::instance().bind(cmd, placePipeline);
	const auto numbers = Scatter::numbers();
	const uint32_t empty[4] = { 0u, std::bit_cast<uint32_t>(numbers.reachPixels), std::bit_cast<uint32_t>(numbers.fullPixels), 0u };
	rhi->cmdPushConstants(cmd, placePipeline, ShaderStage::Compute, empty, sizeof(empty));
	rhi->cmdDispatch(cmd, (jobs + 63) / 64, 1, 1);
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	const uint32_t grow[4] = { 1u, empty[1], empty[2], 0u };
	rhi->cmdPushConstants(cmd, placePipeline, ShaderStage::Compute, grow, sizeof(grow));
	rhi->cmdDispatch(cmd, (mostCells + 63) / 64, jobs, 1);
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute | PipelineStage::Transfer, AccessMask::ShaderWrite,
		AccessMask::ShaderRead | AccessMask::TransferRead });
	rhi->cmdCopyBuffer(cmd, counts, own.countsBack, 0, 0, static_cast<size_t>(countsRoom) * kCountWords * sizeof(uint32_t));
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Host, AccessMask::TransferWrite, AccessMask::HostRead });
	placeQueue.clear();
}

void ScatterPass::cullShadowCasters(const std::vector<ShadowCascade>& cascades, const CommandListHandle cmd) {
	if (!mState->culled) {
		mState->cull(cmd, cascades);
	}
}

void ScatterPass::State::cull(const CommandListHandle cmd, const std::vector<ShadowCascade>& cascades) {
	culled = true;
	cascadeList.fill(-1);
	if (!ready) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	slot = rhi->frameInFlight() % slotsInFlight.size();
	auto& own = slotsInFlight[slot];
	// What this slot's last sort counted, done with now that the slot comes round again: a few frames late.
	if (own.counted) {
		if (const auto* words = static_cast<const uint32_t*>(rhi->mapBuffer(own.readback, MapMode::Read))) {
			for (int zone = ZoneFull; zone < ZoneFar; ++zone) {
				gStats.instances[zone] = words[zone];
				gStats.triangles[zone] = words[8 + zone];
			}
			gStats.shadowTriangles = words[kStatShadowTriangles];
			rhi->unmapBuffer(own.readback);
		}
	}
	// How many things the chunks this slot placed hold, read back with it: none, and it is never drawn.
	if (!own.placed.empty()) {
		if (const auto* words = static_cast<const uint32_t*>(rhi->mapBuffer(own.countsBack, MapMode::Read))) {
			const size_t held = own.countsBackRoom / (kCountWords * sizeof(uint32_t));
			for (const auto& [key, serial] : own.placed) {
				const auto found = chunks.find(key);
				if (found == chunks.end() || found->second.serial != serial || found->second.slot >= held) {
					continue;
				}
				auto& chunk = found->second;
				chunk.count = (std::min)(words[static_cast<size_t>(chunk.slot) * kCountWords], slots[chunk.slot].room);
				chunk.queued = false;
			}
			rhi->unmapBuffer(own.countsBack);
		}
		own.placed.clear();
	}
	// The grown pool and counts: the old copied into the new before anything reads them.
	if (!copies.empty()) {
		for (const auto& copy : copies) {
			rhi->cmdCopyBuffer(cmd, copy.from, copy.to, 0, 0, copy.bytes);
			rhi->destroyBuffer(copy.from);
			// One grown twice in a frame is copied on from what the copy before wrote.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Transfer, AccessMask::TransferWrite, AccessMask::TransferRead });
		}
		copies.clear();
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Compute, AccessMask::TransferWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	}
	placeChunks(cmd);

	// The cascades fine enough for the tallest thing to cast into, as many as the sort takes; each takes the things of
	// the chunks in its volume, and of those each one tall enough in its texels whose bounds are on its map.
	const auto numbers = Scatter::numbers();
	float tallest = 0.f;
	for (const auto& layer : layers) {
		tallest = (std::max)(tallest, layer.on ? layer.tallest : 0.f);
	}
	std::vector<const ShadowCascade*> taking;
	for (const auto& cascade : cascades) {
		if (cascade.texelsPerMetre * tallest >= numbers.shadowTexels && taking.size() < kCullCascades && cascade.layer < cascadeList.size()) {
			cascadeList[cascade.layer] = static_cast<int>(taking.size());
			taking.push_back(&cascade);
		}
	}
	const auto shapeCount = static_cast<uint32_t>(shapes.size());
	const auto cascadeCount = static_cast<uint32_t>(taking.size());
	const uint32_t keys = shapeCount * kLevels * (2 + cascadeCount);
	const auto chunkCount = static_cast<uint32_t>(drawn.size());
	size_t farOnes = 0;
	for (const auto& list : farByShape) {
		farOnes += list.size();
	}
	SfeScatterCullHead h = head;
	if (!cascades.empty()) {
		const auto travel = Math::normalize(cascades.front().lightDirection);
		h.light[0] = travel.x;
		h.light[1] = travel.y;
		h.light[2] = travel.z;
	}
	h.counts[0] = chunkCount;
	h.counts[2] = cascadeCount;
	h.lists[0] = restShapes;
	h.lists[1] = keys;
	h.lists[2] = chunkCount;
	h.lists[3] = chunkCount + (shapeCount + 1) / 2;
	h.far[0] = static_cast<uint32_t>(farOnes);
	for (uint32_t c = 0; c < cascadeCount; ++c) {
		const auto& m = taking[c]->lightSpace;
		for (int i = 0; i < 4; ++i) {
			h.rowX[c][i] = m[i][0];
			h.rowY[c][i] = m[i][1];
		}
		h.far[1] |= taking[c]->forThisView ? 1u << c : 0u;
		h.perMetre[c / 4][c % 4] = (std::max)(std::sqrt(m[0][0] * m[0][0] + m[1][0] * m[1][0] + m[2][0] * m[2][0]), std::sqrt(m[0][1] * m[0][1] + m[1][1] * m[1][1]
			+ m[2][1] * m[2][1]));
		h.texels[c / 4][c % 4] = taking[c]->texelsPerMetre;
	}
	constexpr size_t kHeadWords = sizeof(SfeScatterCullHead) / sizeof(uint32_t);
	frameWords.assign(kHeadWords + 4 * (chunkCount + (shapeCount + 1) / 2 + 2 * farOnes), 0u);
	std::memcpy(frameWords.data(), &h, sizeof(h));
	uint32_t* words = frameWords.data() + kHeadWords;
	// The most places the things can take: each chunk's in the eye's list and in the list of each cascade the chunk is in,
	// a place for each of its model's shapes. What the GPU leaves out it knows alone, a few frames before it is told here,
	// and a thing with no place would be missing from the picture.
	std::vector<uint32_t> shapesMost(layers.size(), 1u);
	for (const auto& model : models) {
		auto& most = shapesMost[kinds[model.kind].layer];
		most = (std::max)(most, model.shapes);
	}
	size_t places = farOnes;
	for (uint32_t i = 0; i < chunkCount; ++i) {
		const auto& chunk = drawn[i];
		uint32_t inside = 0;
		for (uint32_t c = 0; c < cascadeCount; ++c) {
			if (FrustumModule::AABB::isOnFrustum(taking[c]->casterVolume, Math::Vec3{ chunk.box[0], chunk.box[1], chunk.box[2] },
				Math::Vec3{ chunk.box[3], chunk.box[4], chunk.box[5] })) {
				inside |= 1u << c;
			}
		}
		places += size_t{ chunk.things } * (1 + std::popcount(inside)) * shapesMost[chunk.layer];
		words[i * 4] = chunk.first;
		words[i * 4 + 1] = chunk.room;
		words[i * 4 + 2] = inside;
		words[i * 4 + 3] = chunk.slot * kCountWords;
	}
	uint32_t* ranges = words + 4 * chunkCount;
	auto* laid = reinterpret_cast<float*>(ranges + 4 * ((shapeCount + 1) / 2));
	uint32_t at = 0;
	for (uint32_t p = 0; p < shapeCount; ++p) {
		const auto& list = farByShape[p];
		ranges[p * 2] = at;
		ranges[p * 2 + 1] = static_cast<uint32_t>(list.size());
		at += static_cast<uint32_t>(list.size());
		for (const auto& placed : list) {
			std::memcpy(laid, &placed, sizeof(placed));
			laid += 8;
		}
	}
	const auto ensure = [&](BufferHandle& buffer, size_t& room, const size_t bytes, const BufferUsage usage, const CpuAccess access, const char* name) {
		if (buffer && room >= bytes) {
			return;
		}
		if (buffer) {
			rhi->destroyBuffer(buffer);
		}
		room = bytes * 5 / 4 + 4096;
		BufferDesc desc;
		desc.size = room;
		desc.usage = usage;
		desc.cpuAccess = access;
		desc.debugName = name;
		desc.always = "what is scattered on the ground is drawn from it every frame";
		buffer = rhi->createBuffer(desc);
	};
	ensure(own.frameWords, own.frameRoom, frameWords.size() * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::Write, "Scatter sort frame");
	ensure(own.lists, own.listsRoom, (keys * 2 + kStats) * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, "Scatter sort lists");
	if (const size_t room = placesRoom.fit(places, 1024); room != placesMade || !sorted) {
		const auto make = [&](BufferHandle& buffer, const size_t stride, const char* name) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
			BufferDesc desc;
			desc.size = room * stride;
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = name;
			desc.always = "what is scattered on the ground is drawn from it every frame";
			buffer = rhi->createBuffer(desc);
		};
		make(sorted, sizeof(SfeScatterPlaced), "Scatter sorted");
		make(poses, kPoseBytes, "Scatter poses");
		placesMade = room;
	}
	rhi->updateBuffer(own.frameWords, 0, frameWords.size() * sizeof(uint32_t), frameWords.data());
	rhi->updateDescriptorSets({
		{ .set = own.cullSet, .binding = 1, .buffers{ { modelTable } } },
		{ .set = own.cullSet, .binding = 2, .buffers{ { pool } } },
		{ .set = own.cullSet, .binding = 3, .buffers{ { own.frameWords } } },
		{ .set = own.cullSet, .binding = 4, .buffers{ { own.lists } } },
		{ .set = own.cullSet, .binding = 5, .buffers{ { own.commands } } },
		{ .set = own.cullSet, .binding = 6, .buffers{ { sorted } } },
		{ .set = own.cullSet, .binding = 7, .buffers{ { own.readback } } },
		{ .set = own.cullSet, .binding = 8, .buffers{ { counts } } },
		{ .set = own.cullSet, .binding = 9, .buffers{ { shapeTable } } },
		{ .set = own.cullSet, .binding = 16, .buffers{ { blockAlloc.buffer, 0, sizeof(SfeScatterBlock) } } },
		{ .set = own.cullSet, .binding = 17, .images{ { heights, nearest } } },
		{ .set = own.poseSet, .binding = 1, .buffers{ { modelTable } } },
		{ .set = own.poseSet, .binding = 5, .buffers{ { cameraMatrices } } },
		{ .set = own.poseSet, .binding = 21, .buffers{ { sorted } } },
		{ .set = own.poseSet, .binding = 29, .buffers{ { poses } } },
		{ .set = own.poseSet, .binding = 30, .buffers{ { own.lists } } },
		{ .set = own.poseSet, .binding = 16, .buffers{ { blockAlloc.buffer, 0, sizeof(SfeScatterBlock) } } },
		{ .set = own.poseSet, .binding = 17, .images{ { heights, nearest } } },
		{ .set = own.drawSet, .binding = 5, .buffers{ { cameraMatrices } } },
		{ .set = own.drawSet, .binding = 9, .buffers{ { shapeTable } } },
		{ .set = own.drawSet, .binding = 29, .buffers{ { poses } } },
		{ .set = own.drawSet, .binding = 16, .buffers{ { blockAlloc.buffer, 0, sizeof(SfeScatterBlock) } } },
		{ .set = own.drawSet, .binding = 17, .images{ { heights, nearest } } },
	});
	{
		WriteDescriptor array{};
		array.set = own.drawSet;
		array.binding = 22;
		for (const auto& texture : textures) {
			array.images.push_back({ texture, textureSampler });
		}
		rhi->updateDescriptorSets({ array });
	}

	// The frame before done with the lists and the poses, which are the one pair for every frame.
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute | PipelineStage::VertexShader, PipelineStage::Compute,
		AccessMask::ShaderRead | AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	// The counts cleared, counted a workgroup a chunk, laid out with their draws, and the things put in their lists.
	rhi->cmdBindPipeline(cmd, cullPipeline);
	rhi->cmdBindDescriptorSets(cmd, cullPipeline, 0, &own.cullSet, 1, &blockAlloc.offset, 1);
	UserFrameSet::instance().bind(cmd, cullPipeline);
	const auto step = [&](const uint32_t which, const uint32_t count, const uint32_t groups) {
		if (groups == 0) {
			return;
		}
		const uint32_t push[4] = { which, count, static_cast<uint32_t>(placesMade), 0u };
		rhi->cmdPushConstants(cmd, cullPipeline, ShaderStage::Compute, push, sizeof(push));
		rhi->cmdDispatch(cmd, groups, 1, 1);
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
	};
	const uint32_t cleared = keys * 2 + kStats;
	step(0, cleared, (cleared + 255) / 256);
	step(1, 0, chunkCount);
	step(2, 0, 1);
	step(3, 0, chunkCount);
	// Then each place's pose, for its vertices to read.
	rhi->cmdBindPipeline(cmd, posePipeline);
	rhi->cmdBindDescriptorSets(cmd, posePipeline, 0, &own.poseSet, 1, &blockAlloc.offset, 1);
	UserFrameSet::instance().bind(cmd, posePipeline);
	const uint32_t posing[4] = { keys * 2 + kStatPlaces, 0u, 0u, 0u };
	rhi->cmdPushConstants(cmd, posePipeline, ShaderStage::Compute, posing, sizeof(posing));
	if (places > 0) {
		rhi->cmdDispatch(cmd, static_cast<uint32_t>((std::min)((places + 63) / 64, static_cast<size_t>(kPoseGroupsMost))), 1, 1);
	}
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::DrawIndirect | PipelineStage::VertexShader, AccessMask::ShaderWrite,
		AccessMask::IndirectCommandRead | AccessMask::ShaderRead });
	rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Host, AccessMask::ShaderWrite, AccessMask::HostRead });
	own.counted = true;
}

void ScatterPass::State::drawThings(const CommandListHandle cmd, const PipelineHandle cards, const PipelineHandle relief, SfeScatterDraw params, const int cascade) {
	auto* rhi = Engine::instance()->rhi();
	const auto& own = slotsInFlight[slot];
	const auto all = static_cast<uint32_t>(shapes.size());
	params.params[3] = std::clamp(kTileFlattest, 0.f, 1.f);
	// The cards and the solid ones without a relief on `cards`; the solid ones on `relief`, tessellated, where there is
	// one. Each its list of draws, those with things in them, as many as the list says.
	for (const bool solidTurn : { false, true }) {
		const uint32_t list = (cascade < 0 ? 0u : 2u + 2u * static_cast<uint32_t>(cascade)) + (solidTurn ? 1u : 0u);
		const uint32_t most = (solidTurn ? all - restShapes : restShapes) * (cascade < 0 ? kRunLevels : kLevels);
		if (most == 0) {
			continue;
		}
		const bool tessellated = solidTurn && relief;
		const auto bound = tessellated ? relief : cards;
		params.params[2] = tessellated ? 1.f : 0.f;
		rhi->cmdBindPipeline(cmd, bound);
		// After the pipeline: OpenGL keeps the vertex and index buffers on the pipeline's VAO.
		rhi->cmdBindVertexBuffer(cmd, 0, vertices, 0);
		rhi->cmdBindIndexBuffer(cmd, indices, IndexType::Uint32, 0);
		rhi->cmdBindDescriptorSets(cmd, bound, 0, &own.drawSet, 1, &blockAlloc.offset, 1);
		UserFrameSet::instance().bind(cmd, bound);
		rhi->cmdPushConstants(cmd, bound, tessellated ? ShaderStage::Vertex | ShaderStage::Fragment | ShaderStage::TessControl | ShaderStage::TessEval
			: ShaderStage::Vertex | ShaderStage::Fragment, &params, sizeof(params));
		rhi->cmdDrawIndexedIndirectCount(cmd, own.commands, (kListCounts + 5 * listStart(list)) * sizeof(uint32_t), own.commands, list * sizeof(uint32_t),
			most, 5 * sizeof(uint32_t));
	}
}

void ScatterPass::drawShadowCasters(const ShadowCascade& shadow) {
	auto& s = *mState;
	if (!s.ready || shadow.layer >= s.cascadeList.size() || s.cascadeList[shadow.layer] < 0) {
		return;
	}
	SfeScatterDraw params{};
	for (int c = 0; c < 4; ++c) {
		for (int row = 0; row < 4; ++row) {
			params.viewProj[c][row] = shadow.lightSpace[c][row];
		}
	}
	params.params[0] = 1.f;
	// The pieces a metre a relief is cut into at most on this map (scatter_relief.tesc).
	const float texels = Scatter::numbers().reliefShadowTexels;
	params.params[1] = texels > 0.f ? shadow.texelsPerMetre / texels : 0.f;
	s.drawThings(shadow.cmd, s.shadowPipeline, s.reliefShadowPipeline, params, s.cascadeList[shadow.layer]);
	++gStats.shadowCascades;
}

void ScatterPass::State::skylineBin(const SkylineWork& work, const int bin, const SkylineNumbers& numbers, float& line, std::vector<FarCell>& cells) const {
	const float eyeX = work.eye[0];
	const float eyeY = work.eye[1];
	const float eyeZ = work.eye[2];
	const auto& standsOver = work.standsOver;
	const auto& skylineGrows = work.grows;
	cells.clear();
	const float half = field.size * 0.5f;
	const float angle = (static_cast<float>(bin) + 0.5f) / static_cast<float>(kSkylineBins) * Math::kTwoPi;
	const float alongX = std::sin(angle);
	const float alongZ = std::cos(angle);
	// The finest lattice's spacing, where the near ones start to shrink away; its cells by the coarsest they stand in.
	const float from = numbers.from;
	const float finest = (std::max)(numbers.spacing * from, 0.2f);
	const float far = numbers.far;
	const auto lattice = [&](const float d) { return std::clamp(static_cast<int>(std::floor(std::log2((std::max)(d, from) / from))), 0, kFarLattices - 1); };
	const auto ground = [&](const float x, const float z, float& h) {
		const float localX = x - fieldPos[0];
		const float localZ = z - fieldPos[2];
		if (std::fabs(localX) >= half || std::fabs(localZ) >= half) {
			return false;
		}
		h = fieldPos[1] + groundAt(localX, localZ);
		return true;
	};
	// The ground marched along the bearing, a step no longer than a cell of the lattice there: the highest angle what
	// stands on it rises to (the ground and what the application says stands over it), and where the ground was.
	struct Sample {
		float d;
		float h;
	};
	static thread_local std::vector<Sample> samples;
	samples.clear();
	float highest = -1e9f;
	for (float d = 2.f; d < far;) {
		float h = 0.f;
		const float x = eyeX + alongX * d;
		const float z = eyeZ + alongZ * d;
		if (!ground(x, z, h)) {
			break;
		}
		samples.push_back({ d, h });
		const float stands = h + (standsOver ? standsOver(x, z) : 0.f);
		highest = (std::max)(highest, (stands - eyeY) / d);
		d += d < from ? (std::max)(2.f, d * 0.05f) : finest * static_cast<float>(1 << lattice(d));
	}
	line = highest;
	if (mapTexels.empty() || !skylineGrows) {
		return;
	}
	// The cells near that line: every sample whose thing would reach over it, with the cells round it on its lattice;
	// each cell the one of the finest lattice its coarser ones chose down to it, so the coarser lattices' cells are some
	// of the finer one's, the same wherever the eye is. Kept by the bearing they are on, so no two bearings draw one.
	static thread_local std::vector<std::array<int, 3>> found;
	found.clear();
	const float tall = numbers.tall;
	for (const auto& sample : samples) {
		if (sample.d < from) {
			continue;
		}
		const int k = lattice(sample.d);
		const float spacing = finest * static_cast<float>(1 << k);
		const float top = tall * (std::min)(numbers.grow * spacing, numbers.growMost) + 0.5f;
		if (!Rules::reachesHorizon(sample.h, top, sample.d, eyeY, highest, numbers.below, spacing)) {
			continue;
		}
		const int cx = static_cast<int>(std::floor((eyeX + alongX * sample.d) / spacing));
		const int cz = static_cast<int>(std::floor((eyeZ + alongZ * sample.d) / spacing));
		for (int j = -1; j <= 1; ++j) {
			for (int i = -1; i <= 1; ++i) {
				const auto [bx, bz] = Rules::representative(k, cx + i, cz + j);
				found.push_back({ bx, bz, k });
			}
		}
	}
	std::sort(found.begin(), found.end());
	found.erase(std::unique(found.begin(), found.end(), [](const auto& a, const auto& b) { return a[0] == b[0] && a[1] == b[1]; }), found.end());
	const auto& layer = layers[static_cast<size_t>(skylineLayer)];
	for (const auto& [bx, bz, k] : found) {
		const float x = (static_cast<float>(bx) + Rules::cellRandom(bx, bz, 41)) * finest;
		const float z = (static_cast<float>(bz) + Rules::cellRandom(bx, bz, 42)) * finest;
		const float bearing = std::atan2(x - eyeX, z - eyeZ);
		const int on = static_cast<int>(std::floor((bearing < 0.f ? bearing + Math::kTwoPi : bearing) / Math::kTwoPi * static_cast<float>(kSkylineBins)));
		if (on % kSkylineBins != bin) {
			continue;
		}
		const float localX = x - fieldPos[0];
		const float localZ = z - fieldPos[2];
		if (std::fabs(localX) >= half || std::fabs(localZ) >= half) {
			continue;
		}
		Scatter::At at;
		at.x = x;
		at.z = z;
		at.ground = groundAt(localX, localZ);
		at.map = mapAt(localX, localZ);
		at.cellX = bx;
		at.cellZ = bz;
		const auto grown = skylineGrows(at);
		if (grown.kind < 0 || static_cast<size_t>(grown.kind) >= layer.decl.kinds.size()) {
			continue;
		}
		const auto& kind = kinds[layer.firstKind + static_cast<uint32_t>(grown.kind)];
		if (kind.models == 0) {
			continue;
		}
		FarCell cell;
		cell.x = x;
		cell.y = fieldPos[1] + at.ground;
		cell.z = z;
		cell.scale = grown.scale;
		cell.yaw = Rules::cellRandom(bx, bz, 5) * Math::kTwoPi;
		cell.shade = grown.shade;
		cell.lot = (std::max)(Rules::cellRandom(bx, bz, 7), 1e-4f);
		cell.model = kind.firstModel + Rules::cellHash(bx, bz, 8) % kind.models;
		cell.rank = Rules::rank(bx, bz, kFarLattices);
		cells.push_back(cell);
	}
}

void ScatterPass::State::silhouettes(const SystemsModule::RenderData& data) {
	const auto& eye = data.mCameraPos;
	const auto& frustum = data.mCamFrustum;
	const auto numbers = Scatter::numbers();
	const auto& layer = layers[static_cast<size_t>(skylineLayer)];
	const float from = layer.fadeFrom;
	const float reach = layer.reach;
	const float far = (std::max)(numbers.farReach, reach + 10.f);
	// The bearings in view, a few more either side: worked out again, all of them together, once any has its eye off
	// where it is now, so every one in view is from one place and none draws a cell another has.
	const auto binOf = [](const float x, const float z) {
		const float bearing = std::atan2(x, z);
		return static_cast<int>(std::floor((bearing < 0.f ? bearing + Math::kTwoPi : bearing) / Math::kTwoPi * static_cast<float>(kSkylineBins))) % kSkylineBins;
	};
	std::vector<uint8_t> inView(kSkylineBins, 0);
	for (int b = 0; b < kSkylineBins; ++b) {
		const float angle = (static_cast<float>(b) + 0.5f) / static_cast<float>(kSkylineBins) * Math::kTwoPi;
		for (const float d : { from, far * 0.5f, far }) {
			const Math::Vec3 at{ eye.x + std::sin(angle) * d, eye.y, eye.z + std::cos(angle) * d };
			if (FrustumModule::AABB::isOnFrustum(frustum, at, Math::Vec3{ d * 0.1f, d * 0.5f, d * 0.1f })) {
				inView[b] = 1;
				break;
			}
		}
	}
	// The line worked out in the background taken in once it is done: its bearings all from its eye.
	if (skylineWork && skylineWork->done.valid() && skylineWork->done.ready()) {
		auto& work = *skylineWork;
		for (size_t i = 0; i < work.bins.size(); ++i) {
			const int b = work.bins[i];
			skyline[b] = work.lines[i];
			farCells[b].swap(work.cells[i]);
			skylineEye[b] = work.eye;
		}
		work.done.reset();
	}
	const float move2 = numbers.farMove * numbers.farMove;
	bool stale = false;
	for (int b = 0; b < kSkylineBins && !stale; ++b) {
		const auto& at = skylineEye[b];
		const float dx = at[0] - eye.x;
		const float dy = at[1] - eye.y;
		const float dz = at[2] - eye.z;
		stale = inView[b] && dx * dx + dy * dy + dz * dz > move2;
	}
	// Off where it was: the bearings in view worked out again from here on the workers, while this frame and those
	// after it draw by the line as it is, so the frame never waits for the march however fast the eye goes.
	if (stale && !(skylineWork && skylineWork->done.valid())) {
		if (!skylineWork) {
			skylineWork = std::make_unique<SkylineWork>();
		}
		auto& work = *skylineWork;
		work.eye = { eye.x, eye.y, eye.z };
		work.standsOver = Scatter::standsOver();
		work.grows = Scatter::skylineGrows();
		work.bins.clear();
		for (int b = 0; b < kSkylineBins; ++b) {
			if (inView[b] || inView[(b + 1) % kSkylineBins] || inView[(b + kSkylineBins - 1) % kSkylineBins]) {
				work.bins.push_back(b);
			}
		}
		work.lines.assign(work.bins.size(), 0.f);
		work.cells.resize(work.bins.size());
		const SkylineNumbers skylineNumbers{ from, far, layer.meanSize, numbers.farSpacing, numbers.farGrow, numbers.farGrowMost, numbers.farBelow };
		work.done = SFE::Tasks::run([this, &work, skylineNumbers] {
			SFE::Tasks::forEach(work.bins.size(), [&](const size_t i) {
				skylineBin(work, work.bins[i], skylineNumbers, work.lines[i], work.cells[i]);
			}, 4, "Scatter skyline");
		}, SFE::Tasks::Priority::Normal, "Scatter skyline");
	}
	// Each cell drawn by how far its thing reaches over the line, coming in where the near ones shrink away and going
	// out towards farReach; grown with its lattice's spacing, and shrinking away as its lattice gives way to the next.
	const float finest = (std::max)(numbers.farSpacing * from, 0.2f);
	for (int b = 0; b < kSkylineBins; ++b) {
		if (!inView[b]) {
			continue;
		}
		for (const auto& cell : farCells[b]) {
			const float dx = cell.x - eye.x;
			const float dz = cell.z - eye.z;
			const float d = std::sqrt(dx * dx + dz * dz);
			const float level = Rules::level(d, from, kFarLattices);
			const float lasts = Rules::lasts(cell.rank, level, kFarLattices);
			if (lasts <= 0.f) {
				continue;
			}
			const float spacing = finest * std::exp2(level);
			const float grow = (std::min)(numbers.farGrow * spacing, numbers.farGrowMost);
			const auto& model = models[cell.model];
			const float top = model.height * grow * cell.scale;
			const float over = cell.y + top - eye.y - skyline[binOf(dx, dz)] * d;
			const float shown = lasts * Math::smooth(-top * numbers.farBelow, 0.25f * top, over) * Math::smooth(from, reach, d)
				* (1.f - Math::smooth(far * 0.85f, far, d));
			if (shown <= 0.01f) {
				continue;
			}
			if (!FrustumModule::AABB::isOnFrustum(frustum, Math::Vec3{ cell.x, cell.y + top * 0.5f, cell.z }, Math::Vec3{ top, top, top })) {
				continue;
			}
			SfeScatterPlaced placed{};
			placed.posScale[0] = cell.x;
			placed.posScale[1] = cell.y;
			placed.posScale[2] = cell.z;
			placed.posScale[3] = cell.scale * grow * shown;
			placed.more[0] = cell.yaw;
			placed.more[1] = cell.shade;
			// Its lot below 0 says it is far: scatter_pose.cs takes it as it is.
			placed.more[2] = -cell.lot;
			placed.bits = cell.model & 0xffffu;
			for (uint32_t p = model.firstShape; p < model.firstShape + model.shapes; ++p) {
				farByShape[p].push_back(placed);
				gStats.triangles[ZoneFar] += shapes[p].row.indexCount[kLevels - 1] / 3;
			}
			++gStats.instances[ZoneFar];
		}
	}
}

void ScatterPass::State::bakeMap(const CommandListHandle cmd) {
	auto* rhi = Engine::instance()->rhi();
	rhi->updateDescriptorSets({
		{ .set = mapSet, .binding = 16, .buffers{ { blockAlloc.buffer, 0, sizeof(SfeScatterBlock) } } },
		{ .set = mapSet, .binding = 17, .images{ { heights, nearest } } },
	});
	RenderPassBeginInfo begin;
	begin.renderPass = mapPass;
	begin.framebuffer = mapFbo;
	begin.width = mapSize;
	begin.height = mapSize;
	rhi->cmdBeginRenderPass(cmd, begin);
	rhi->cmdBindPipeline(cmd, mapPipeline);
	rhi->cmdBindDescriptorSets(cmd, mapPipeline, 0, &mapSet, 1, &blockAlloc.offset, 1);
	UserFrameSet::instance().bind(cmd, mapPipeline);
	Utils::renderQuad(cmd);
	rhi->cmdEndRenderPass(cmd);
}

void ScatterPass::render(SystemsModule::RenderData& renderDataHandle, const CommandListHandle cmd) {
	FUNCTION_BENCHMARK;
	auto& s = *mState;
	if (!s.enabled || s.shapes.empty() || !s.mapPipeline || !s.pipeline) {
		return;
	}
	auto* rhi = Engine::instance()->rhi();
	if (!s.blockAlloc) {
		s.blockAlloc = rhi->allocTransient(s.block);
	}
	if (!s.mapBaked) {
		s.bakeMap(cmd);
		s.mapBaked = true;
	}
	// Sorted before the pass begins, should no shadow cascade have asked for it.
	if (!s.culled) {
		s.cull(cmd, {});
	}
	if (!s.ready) {
		return;
	}
	const auto gBuffer = renderDataHandle.frame.framebuffer(FrameId::GBufferFbo);
	if (!gBuffer) {
		return;
	}
	const auto& screen = Engine::instance()->getWindow()->getScreenData();
	RenderPassBeginInfo begin;
	begin.renderPass = s.gBufferPass;
	begin.framebuffer = gBuffer;
	begin.width = screen.renderW;
	begin.height = screen.renderH;
	rhi->cmdBeginRenderPass(cmd, begin);
	s.drawThings(cmd, s.pipeline, s.reliefPipeline, SfeScatterDraw{}, -1);
	rhi->cmdEndRenderPass(cmd);
}
