#include "SceneImpostors.h"
#include "ImpostorShare.h"

#include <algorithm>
#include <cmath>
#include <array>
#include <queue>
#include <cstring>
#include <cstdio>
#include <mutex>
#include <string>

#include <imgui.h>
#include <json/value.h>
#include <json/writer.h>

#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/VertexStreams.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/DebugPanels.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "renderModule/ImpostorRule.h"
#include "renderModule/LodRule.h"
#include "renderModule/MaterialRules.h"
#include "renderModule/MaterialTextures.h"
#include "renderModule/PerFrame.h"
#include "renderModule/UserFrameSet.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render {
#include "../../bin/shaders/sfe_impostor_steps.glsl"
	namespace {
		constexpr uint32_t kGrid = ImpostorRule::kSfeImpostorFrames;
		constexpr uint32_t kFrames = kGrid * kGrid;
		constexpr uint32_t kTexels = ImpostorRule::kSfeImpostorTexels;
		constexpr uint32_t kLevels = ImpostorRule::kSfeImpostorLevels;
		constexpr uint32_t kAtlasSide = kGrid * kTexels;
		constexpr uint32_t kSizes = ImpostorRule::kSfeImpostorSizes;
		constexpr uint32_t kCells = ImpostorRule::kSfeImpostorCells;
		constexpr uint32_t kCellTexels = kAtlasSide / kCells;
		// The atlas's pictures are block compressed (BC7): a layer's blocks along a side, a level's half the last's. A place's
		// blocks are packed into a texture of their own (mBlocks), then copied into the place: the levels side by side and one
		// under another past the first, the three pictures (colour, shape, surface) each below the last.
		constexpr uint32_t kBlock = 4;
		constexpr uint32_t kAtlasBlocks = kAtlasSide / kBlock;
		// The layers held past those with a place taken in them, beside BufferRoom's quarter: so it is made larger a few
		// times as the land comes into view.
		constexpr size_t kSpareLayers = 16;
		static_assert((kTexels >> (kLevels - 1)) >= kBlock, "a frame's side is less than a block at the last level: two frames would "
			"share one");
		// Where a level's blocks begin in a picture's packed ones.
		struct Corner {
			uint32_t x;
			uint32_t y;
		};
		constexpr Corner levelBlocks(const uint32_t level) {
			Corner at{ level == 0 ? 0u : kAtlasBlocks, 0u };
			for (uint32_t l = 1; l < level; ++l) {
				at.y += kAtlasBlocks >> l;
			}
			return at;
		}
		// A frame's texels along a side in the bake: twice the atlas's finest, so even its finest level is each texel the
		// coverage of four of the bake's.
		constexpr uint32_t kBakeTexels = 2 * kTexels;
		// The packing's work groups along a side, and what one of them holds and its threads share out (impostor_pack.cs).
		constexpr uint32_t kPackGroups = kGrid * kBakeTexels / kSfeImpostorPackTile;
		static_assert(kBakeTexels % kSfeImpostorPackTile == 0 && (kBakeTexels / kTexels << (kSizes - 1)) <= kSfeImpostorPackTile / 8
			&& (kBakeTexels / kTexels << (kLevels - 1)) * kBlock <= kSfeImpostorPackTile, "a group of the packing holds whole frames' "
			"tiles, a thread of it whole texels of the smallest place, and a block of the last level");
		// The ways an impostor is measured from (sfeImpostorTestPlace), and the bake's layers: a frame each, then a way each.
		constexpr uint32_t kTests = ImpostorRule::kSfeImpostorTests;
		constexpr uint32_t kBakeLayers = kFrames + kTests;
		constexpr uint32_t kScales = PictureMeasure::kScales;
		static_assert(kBakeTexels % 16 == 0 && (kBakeTexels & (kBakeTexels - 1)) == 0 && kBakeTexels <= (1u << (kScales - 1)),
			"impostor_measure.cs takes a bake's picture as 16 x 16 blocks, looked at a texel, 2, 4 ... the whole picture a side, "
			"no more scales than PictureMeasure's");
		// The most impostors made a frame (Geometry/impostorBakes' most): what a slot's measures have room for.
		constexpr uint32_t kMostJobs = 16;
		// A shape's copies stand upright when their up is within this of the world's (cos 30 degrees).
		constexpr float kUpright = 0.866f;
		// The atlas as last shared out (SceneImpostors::plan), told by the command "impostors" and the panel Engine >
		// Impostors: its cells and those given, what giving every copy wanted its place would take and every copy its place
		// as sharp as the picture, the pixels shown so of those that would be, and the shapes by the size they are given.
		struct AtlasReport {
			std::mutex mutex;
			uint64_t cells = 0;
			uint32_t layers = 0;
			uint64_t given = 0;
			uint64_t made = 0;
			uint64_t allShown = 0;
			uint64_t allSharp = 0;
			uint64_t sharpPixels = 0;
			uint64_t sharpWanted = 0;
			std::array<uint32_t, ImpostorRule::kSfeImpostorSizes + 1> shapes{};
			// The shapes measured, by what they were measured to stray by in texels of their finest frames: within one, 1.5,
			// 2, 3, 4, more.
			uint32_t measured = 0;
			std::array<uint32_t, 6> byTexels{};
			// The same shapes by what their frames' ways apart alone leave (the parallax measured, a texel aside) in texels of
			// their finest frames, within each of kParallax, and the drawing each bucket's shapes save at their finest place:
			// how much finer frames would bring them nearer.
			static constexpr std::array<float, 6> kParallax = { 0.25f, 0.5f, 0.75f, 1.f, 1.5f, 2.f };
			std::array<uint32_t, 7> parallax{};
			std::array<uint64_t, 7> parallaxSaved{};

			Json::Value json() {
				std::lock_guard lock(mutex);
				Json::Value v;
				v["cells"] = Json::UInt64(cells);
				v["layers"] = layers;
				v["given"] = Json::UInt64(given);
				v["made"] = Json::UInt64(made);
				v["everyCopyShown"] = Json::UInt64(allShown);
				v["everyCopySharp"] = Json::UInt64(allSharp);
				v["sharpPixels"] = Json::UInt64(sharpPixels);
				v["sharpWanted"] = Json::UInt64(sharpWanted);
				Json::Value& by = v["shapes"];
				by["whole"] = shapes[0];
				by["quarter"] = shapes[1];
				by["sixteenth"] = shapes[2];
				by["none"] = shapes[3];
				v["measured"] = measured;
				Json::Value& texels = v["measuredByTexels"];
				for (const uint32_t n : byTexels) {
					texels.append(n);
				}
				Json::Value& apart = v["parallaxByTexels"];
				for (const float bound : kParallax) {
					apart["within"].append(bound);
				}
				for (size_t i = 0; i < parallax.size(); ++i) {
					apart["shapes"].append(parallax[i]);
					apart["saved"].append(Json::UInt64(parallaxSaved[i]));
				}
				return v;
			}
			std::string text() {
				std::lock_guard lock(mutex);
				char line[800];
				std::snprintf(line, sizeof(line),
					"Cells %llu (%u layers of 16), given %llu, holding made %llu\n"
					"Every copy wanted shown: %llu cells\n"
					"Every copy as sharp as the picture: %llu cells\n"
					"Pixels sharp: %.1f%% of %llu\n"
					"Shapes: whole %u, quarter %u, sixteenth %u, none %u\n"
					"Measured %u, straying by texels of their finest: 1: %u, 1.5: %u, 2: %u, 3: %u, 4: %u, more: %u",
					static_cast<unsigned long long>(cells), layers, static_cast<unsigned long long>(given),
					static_cast<unsigned long long>(made), static_cast<unsigned long long>(allShown),
					static_cast<unsigned long long>(allSharp),
					sharpWanted ? 100.0 * static_cast<double>(sharpPixels) / static_cast<double>(sharpWanted) : 100.0,
					static_cast<unsigned long long>(sharpWanted), shapes[0], shapes[1], shapes[2], shapes[3], measured, byTexels[0],
					byTexels[1], byTexels[2], byTexels[3], byTexels[4], byTexels[5]);
				return line;
			}
		};
		AtlasReport gAtlas;

		// The places are shared out again (SceneImpostors::plan) every so many frames.
		constexpr uint64_t kPlanFrames = 30;
		// A place whose shape was wanted within these frames is not given to another: the walks' word of it comes back a
		// few frames late.
		constexpr uint64_t kKeepFrames = 12;
		// A shape whose textures went before it was made is not tried again for these frames.
		constexpr uint64_t kRetryFrames = 240;

		int& kTriangles = Params::value("Geometry", "impostorTriangles", 0, { .help = "A shape whose coarsest level has no "
			"more triangles than this has no impostor, its triangles drawn as far as they show (0: every shape has one -- a few "
			"hundred triangles of a crown's cut-out cards far off cost more than its impostor).", .min = 0, .max = 5000 });
		int& kLayers = Params::value("Geometry", "impostorLayers", 128, { .help = "The impostors' atlas's layers at most, 2 MB each, "
			"those with a place taken in them on the device; 16 cells a layer, shared out by the drawing each cell saves: a "
			"shape's place a whole layer, a quarter or a sixteenth. Changed: every impostor made again.", .min = 4, .max = 256 });
		int& kBakes = Params::value("Geometry", "impostorBakes", 2, { .help = "Impostors made a frame at most, those whose "
			"place saves most drawing first, each as soon as its shape's textures are on the device whole.", .min = 1,
			.max = static_cast<int>(kMostJobs) });

		RenderHardwareInterface* device() {
			return Engine::instance()->rhi();
		}


		// The sphere round a box: its middle and half its diagonal.
		void sphereOf(const Math::Vec3& lo, const Math::Vec3& hi, Math::Vec3& centre, float& radius) {
			centre = (lo + hi) * 0.5f;
			radius = Math::length(hi - lo) * 0.5f;
		}

		uint64_t keyOf(const SceneImpostors::Source& source) {
			uint64_t key = 1469598103934665603ull;
			const auto mix = [&key](const uint64_t v) {
				key ^= v;
				key *= 1099511628211ull;
			};
			for (const auto& part : source.parts) {
				mix(part.mesh.meshId);
				mix(part.part);
				mix(MaterialRules::materialHash(part.material));
			}
			for (const float v : { source.lo.x, source.lo.y, source.lo.z, source.hi.x, source.hi.y, source.hi.z }) {
				uint32_t bits = 0;
				std::memcpy(&bits, &v, sizeof(bits));
				mix(bits);
			}
			return key;
		}

		// The level a part of a shape of `radius` is baked at: the coarsest that strays from its full mesh by no more than
		// half a texel of the bake.
		template<class Part>
		uint32_t bakeLevel(MeshVaoRegistry& meshes, const Part& part, const float radius) {
			const float texel = 2.f * radius / static_cast<float>(kBakeTexels);
			const auto first = meshes.meshEntry(part.mesh.meshId);
			const float extent = Math::length(Math::Vec3(first.boundsMax[0], first.boundsMax[1], first.boundsMax[2])
				- Math::Vec3(first.boundsMin[0], first.boundsMin[1], first.boundsMin[2]));
			const uint32_t count = (std::min)((std::max)(part.mesh.lodCount, 1u), static_cast<uint32_t>(kSfeMeshLodErrors) + 1u);
			const float allowed = extent > 0.f ? 0.5f * texel / extent : 0.f;
			return LodRule::sfeLodLevel(first.lodErrors, first.lodLost, count, allowed, allowed);
		}
	}

	struct SceneImpostors::ShapeState {
		Source source;
		uint64_t key = 0;
		bool bound = false;        // told of since the groups were last made anew
		bool eligible = false;     // has parts, and more triangles at its coarsest than Geometry/impostorTriangles
		uint32_t triangles = 0;    // at its coarsest: what a copy costs to draw otherwise far off
		uint32_t sway = kNone;     // the material its cards sway as
		bool hemi = true;          // every copy of it stood upright so far
		Slot made;                 // the place holding its frames, none (no layer) while none does
		Slot pending;              // the place it is being made in, till made and measured
		uint64_t job = 0;          // the job last set to make it: only its measure makes the pending place its own
		bool measured = false;     // what it was last made of measured (most): it strays by that, not a texel alone
		std::array<float, kScales> most{};
		bool waiting = false;      // that place taken, its textures held till they are as fine as it draws them
		uint64_t wanted = 0;       // the frame a walk last wanted it in
		uint32_t need = kSizes;    // the size of place wanted then (kSizes: none)
		std::array<uint32_t, kSizes> copiesAt{}; // the copies that wanted it then, by the coarsest size of place that would do
		std::array<uint32_t, kSizes> sharpAt{};  // the same, by the coarsest size of place as sharp as the picture
		uint32_t share = kSizes;   // the size of place it is to have (plan), kSizes for none
		float depth = 0.f;         // the nearest it was wanted at then
		uint64_t failed = 0;       // the frame its textures were found gone, 0 never
		// Its parts' textures, as finely as the bake shows them, and their meshes at the levels they are baked at (bakeLevel), held from the place taken
		// till its bake is drawn: handed to its job once it has one.
		AssetsModule::TextureStreaming::Held held;
		MeshStreaming::Held levels;
	};

	// A shape's impostor to be made on the device: its parts as drawn into the bake.
	struct SceneImpostors::Job {
		uint32_t shape = 0;
		uint64_t id = 0;
		Slot slot;
		SfeImpostorBake push{};
		struct Part {
			// The level's entry, read where it lies in the frame it is drawn in (MeshVaoRegistry::drawnEntry): the
			// meshes' pieces move as their buffers are laid again, and a job may wait frames for its turn.
			uint32_t level = 0;
			uint32_t entry = 0;
			uint32_t part = 0;
			ComponentsModule::Materials materials;
		};
		std::vector<Part> parts;
		// Its parts' textures and their meshes' levels, held as fine as it draws them till it is drawn.
		AssetsModule::TextureStreaming::Held textures;
		MeshStreaming::Held levels;
	};

	SceneImpostors::SceneImpostors() = default;

	SceneImpostors::~SceneImpostors() {
		mMaking.wait();
		auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		if (!rhi) {
			return;
		}
		for (const auto& [frame, set] : mSpentSets) {
			rhi->freeDescriptorSet(set);
		}
		for (const auto pipeline : { mBakePipeline, mPackPipeline, mMeasurePipeline }) {
			if (pipeline) {
				rhi->destroyGraphicsPipeline(pipeline);
			}
		}
		for (const auto& slot : mMeasureSlots) {
			if (slot.set) {
				rhi->freeDescriptorSet(slot.set);
			}
			if (slot.buffer) {
				rhi->destroyBuffer(slot.buffer);
			}
		}
		if (mBakePass) {
			rhi->destroyRenderPass(mBakePass);
		}
		for (const auto layout : { mTextureLayout, mPackLayout, mMeasureLayout }) {
			if (layout) {
				rhi->destroyDescriptorSetLayout(layout);
			}
		}
		if (mRecordBuffer) {
			rhi->destroyBuffer(mRecordBuffer);
		}
		for (const auto sampler : { mSampler, mPackSampler, mMeasureSampler }) {
			if (sampler) {
				rhi->destroySampler(sampler);
			}
		}
		for (const auto module : mModules) {
			rhi->destroyShaderModule(module);
		}
	}

	void SceneImpostors::init() {
		static bool told = false;
		if (!told) {
			told = true;
			RuntimeBridge::RuntimeBridge::instance()->addCommand("impostors",
				"The impostors' atlas as last shared out, as JSON: its cells and those given, the cells holding impostors made, "
				"the cells giving every copy wanted its place would take and every copy its place as sharp as the picture (a "
				"texel no wider than a pixel), the pixels of the picture shown so of those that would be, the shapes by the size "
				"of place given, and the shapes whose impostors were measured, by what they stray by in texels of their finest "
				"frames: within 1, 1.5, 2, 3, 4, more; and by what their frames' ways apart alone leave (parallaxByTexels: within "
				"0.25, 0.5, 0.75, 1, 1.5, 2, more), each bucket with the drawing its shapes save at their finest place.",
				[](const Json::Value&) -> std::string {
					Json::StreamWriterBuilder writer;
					writer["indentation"] = "";
					return Json::writeString(writer, gAtlas.json());
				});
			DebugPanels::add("Engine", "Impostors", [] { ImGui::TextUnformatted(gAtlas.text().c_str()); }, { 380.f, 150.f });
		}
		auto* rhi = device();
		RenderPassDesc bake;
		bake.colorAttachmentCount = 3;
		const TextureFormat bakeFormats[3] = { TextureFormat::SRGB8_ALPHA8, TextureFormat::RGBA16F, TextureFormat::RGBA8 };
		for (uint32_t i = 0; i < 3; ++i) {
			bake.colorAttachments[i].loadOp = AttachmentLoadOp::Clear;
			bake.colorAttachments[i].storeOp = AttachmentStoreOp::Store;
			bake.colorAttachments[i].clearColor = RhiVec4{ 0.f, 0.f, 0.f, 0.f };
			bake.colorAttachments[i].format = bakeFormats[i];
		}
		bake.hasDepthStencil = true;
		bake.depthAttachment.loadOp = AttachmentLoadOp::Clear;
		bake.depthAttachment.storeOp = AttachmentStoreOp::DontCare;
		bake.depthAttachment.clearDepth = 1.f;
		bake.depthAttachment.format = TextureFormat::DEPTH_COMPONENT32F;
		mBakePass = rhi->createRenderPass(bake);

		DescriptorSetLayoutDesc packLayout;
		for (uint32_t binding = 0; binding < 3; ++binding) {
			packLayout.bindings.push_back({ binding, DescriptorType::CombinedImageSampler, ShaderStage::Compute });
		}
		packLayout.bindings.push_back({ 3, DescriptorType::StorageImage, ShaderStage::Compute });
		mPackLayout = rhi->createDescriptorSetLayout(packLayout);
		mTextureLayout = rhi->createDescriptorSetLayout(materialTextureLayout());

		SamplerDesc nearest;
		nearest.minFilter = FilterMode::Nearest;
		nearest.magFilter = FilterMode::Nearest;
		mPackSampler = rhi->createSampler(nearest);
		SamplerDesc linear;
		linear.minFilter = FilterMode::LinearMipmapLinear;
		linear.magFilter = FilterMode::Linear;
		mSampler = rhi->createSampler(linear);
		ComputePipelineDesc packDesc;
		packDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/impostor_pack.cs"));
		packDesc.descriptorSetLayouts = { mPackLayout };
		packDesc.pushConstantSize = sizeof(SfeImpostorPack);
		if (packDesc.compute) {
			mPackPipeline = rhi->createComputePipeline(packDesc);
		}
		// The measure: the bake's colour and shape read between texels, never past a frame's edge, and a slot's buffer.
		DescriptorSetLayoutDesc measureLayout;
		measureLayout.bindings.push_back({ 0, DescriptorType::CombinedImageSampler, ShaderStage::Compute });
		measureLayout.bindings.push_back({ 1, DescriptorType::CombinedImageSampler, ShaderStage::Compute });
		measureLayout.bindings.push_back({ 2, DescriptorType::StorageBuffer, ShaderStage::Compute });
		mMeasureLayout = rhi->createDescriptorSetLayout(measureLayout);
		SamplerDesc between;
		between.minFilter = FilterMode::Linear;
		between.magFilter = FilterMode::Linear;
		mMeasureSampler = rhi->createSampler(between);
		ComputePipelineDesc measureDesc;
		measureDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/impostor_measure.cs"));
		measureDesc.descriptorSetLayouts = { mMeasureLayout };
		measureDesc.pushConstantSize = sizeof(SfeImpostorMeasure);
		if (measureDesc.compute) {
			mMeasurePipeline = rhi->createComputePipeline(measureDesc);
		}
		// The atlas from the start, a layer at least: the draws' sets bind it whether any is made or not.
		mAtlas = makeAtlas(1);
		mReady = mPackPipeline && mMeasurePipeline && mBakePass;
		if (!mReady) {
			LogsModule::Logger::LOG_WARNING("SceneImpostors: the pack's or the measure's pipeline or the bake's pass were not "
				"made; no impostors");
		}
	}

	SceneImpostors::Workshop SceneImpostors::makeWorkshop() const {
		auto* rhi = device();
		Workshop shop;
		const auto bakeTexture = [&](const TextureFormat format, const TextureUsage usage) {
			TextureDesc desc;
			desc.width = kBakeTexels;
			desc.height = kBakeTexels;
			desc.depth = kBakeLayers;
			desc.dimension = TextureDimension::Array;
			desc.format = format;
			desc.usage = usage;
			desc.debugName = "Impostor bake";
			return own(rhi->createTexture(desc));
		};
		shop.colour = bakeTexture(TextureFormat::SRGB8_ALPHA8, TextureUsage::Sampled | TextureUsage::ColorAttachment);
		shop.shape = bakeTexture(TextureFormat::RGBA16F, TextureUsage::Sampled | TextureUsage::ColorAttachment);
		shop.surface = bakeTexture(TextureFormat::RGBA8, TextureUsage::Sampled | TextureUsage::ColorAttachment);
		shop.depth = bakeTexture(TextureFormat::DEPTH_COMPONENT32F, TextureUsage::DepthStencilAttachment);
		FramebufferDesc target;
		target.width = kBakeTexels;
		target.height = kBakeTexels;
		target.layers = kBakeLayers;
		target.renderPass = mBakePass;
		for (const TextureHandle texture : { shop.colour.get(), shop.shape.get(), shop.surface.get() }) {
			target.colorAttachments.push_back({ texture, 0, UINT32_MAX });
		}
		target.depthStencilAttachment = FramebufferAttachmentDesc{ shop.depth, 0, UINT32_MAX };
		shop.target = own(rhi->createFramebuffer(target));
		// The blocks of a place's levels, a texel a block of 16 bytes.
		TextureDesc blocks;
		blocks.width = kAtlasBlocks + kAtlasBlocks / 2;
		blocks.height = 3 * kAtlasBlocks;
		blocks.format = TextureFormat::RGBA32UI;
		blocks.usage = TextureUsage::Sampled | TextureUsage::Storage;
		blocks.debugName = "Impostor bake";
		shop.blocks = own(rhi->createTexture(blocks));
		shop.pack = own(rhi->allocateDescriptorSet(mPackLayout));
		rhi->updateDescriptorSets({
			{ .set = shop.pack, .binding = 0, .images{ { shop.colour, mPackSampler } } },
			{ .set = shop.pack, .binding = 1, .images{ { shop.shape, mPackSampler } } },
			{ .set = shop.pack, .binding = 2, .images{ { shop.surface, mPackSampler } } },
			{ .set = shop.pack, .binding = 3, .images{ { .texture = shop.blocks } } },
		});
		return shop;
	}

	bool SceneImpostors::bakePipeline() {
		if (mBakePipeline) {
			return true;
		}
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		if (!renderSystem || !renderSystem->frameSetLayoutHandle() || !mBakePass) {
			return false;
		}
		auto* rhi = device();
		GraphicsPipelineDesc desc;
		desc.shaders.vertex = keepModule(rhi->loadShader(ShaderStage::Vertex, "shaders/impostor_bake.vs"));
		desc.shaders.fragment = keepModule(rhi->loadShader(ShaderStage::Fragment, "shaders/impostor_bake.fs"));
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			mReady = false;
			return false;
		}
		desc.layout = VertexStreams::layout();
		desc.cullMode = CullMode::None;
		desc.depthStencilState.depthTest = true;
		desc.depthStencilState.depthWrite = true;
		desc.depthStencilState.depthCompareOp = CompareOp::Less;
		desc.renderPass = mBakePass;
		desc.descriptorSetLayouts = { renderSystem->frameSetLayoutHandle(), mTextureLayout };
		// The application's frame data, for its dissolve hook (sfe_user_dissolve.glsl) and the decals laid on a model.
		UserFrameSet::instance().extend(desc);
		desc.pushConstantSize = sizeof(SfeImpostorBake);
		mBakePipeline = rhi->createGraphicsPipeline(desc);
		if (!mBakePipeline) {
			mReady = false;
		}
		return static_cast<bool>(mBakePipeline);
	}

	SceneImpostors::Atlas SceneImpostors::makeAtlas(const uint32_t layers) {
		auto* rhi = device();
		const auto atlas = [&](const TextureFormat format) {
			TextureDesc desc;
			desc.width = kAtlasSide;
			desc.height = kAtlasSide;
			desc.depth = layers;
			desc.mipLevels = kLevels;
			desc.dimension = TextureDimension::Array;
			desc.format = format;
			desc.usage = TextureUsage::Sampled;
			desc.debugName = "Impostors";
			desc.always = "far things are drawn by them every frame";
			return own(rhi->createTexture(desc));
		};
		return { atlas(TextureFormat::BC7_SRGB), atlas(TextureFormat::BC7_UNORM), atlas(TextureFormat::BC7_UNORM), layers };
	}

	void SceneImpostors::fitAtlas() {
		// What the last trade left is still to be copied.
		if (mBefore.layers > 0) {
			return;
		}
		if (mNext) {
			if (!mMaking.ready()) {
				return;
			}
			const auto next = std::exchange(mNext, nullptr);
			mMaking.reset();
			if (!next->colour || !next->shape || !next->surface) {
				return;
			}
			auto* rhi = device();
			rhi->exchangeTextures(mAtlas.colour, next->colour);
			rhi->exchangeTextures(mAtlas.shape, next->shape);
			rhi->exchangeTextures(mAtlas.surface, next->surface);
			mBefore = *next;
			std::swap(mBefore.layers, mAtlas.layers);
			return;
		}
		// The layers up to the last one a place is taken in: takeSlot fills the first ones first.
		uint32_t taken = 0;
		for (size_t cell = mCells.size(); cell > 0 && taken == 0; --cell) {
			if (mCells[cell - 1] != kNone) {
				taken = static_cast<uint32_t>((cell - 1) / (kCells * kCells)) + 1;
			}
		}
		const uint32_t layers = std::clamp(static_cast<uint32_t>(mRoom.fit(taken, taken > 0 ? kSpareLayers : 0)), 1u, (std::max)(mLayerCount, 1u));
		if (layers != mAtlas.layers) {
			mNext = std::make_shared<Atlas>();
			mMaking = SFE::Tasks::run([next = mNext, layers] { *next = makeAtlas(layers); }, SFE::Tasks::Priority::High, "Impostors' atlas");
		}
	}

	void SceneImpostors::carryAtlas(const CommandListHandle cmd) {
		if (mBefore.layers == 0) {
			return;
		}
		std::vector<TextureCopy> copies;
		for (uint32_t layer = 0; layer < (std::min)(mBefore.layers, mAtlas.layers); ++layer) {
			for (uint32_t level = 0; level < kLevels; ++level) {
				copies.push_back({ .srcLevel = level, .srcLayer = layer, .dstLevel = level, .dstLayer = layer, .width = kAtlasSide >> level,
					.height = kAtlasSide >> level });
			}
		}
		auto* rhi = device();
		rhi->cmdCopyTexture(cmd, mBefore.colour, mAtlas.colour, copies.data(), copies.size());
		rhi->cmdCopyTexture(cmd, mBefore.shape, mAtlas.shape, copies.data(), copies.size());
		rhi->cmdCopyTexture(cmd, mBefore.surface, mAtlas.surface, copies.data(), copies.size());
		// Let go of once the frames that read it are done.
		mBefore = {};
	}

	void SceneImpostors::setShape(const uint32_t shape, Source source) {
		if (shape >= mShapes.size()) {
			mShapes.resize(shape + 1);
			mRecords.resize(shape + 1);
			mAllDirty = true;
		}
		if (!mShapes[shape]) {
			mShapes[shape] = std::make_unique<ShapeState>();
		}
		auto& state = *mShapes[shape];
		const uint64_t key = keyOf(source);
		// Made of other parts or materials now: its frames are no longer it.
		if (key != state.key) {
			dropSlots(shape);
			state.key = key;
			state.failed = 0;
			state.measured = false;
		}
		state.source = std::move(source);
		state.bound = true;
		state.sway = kNone;
		for (const auto& part : state.source.parts) {
			if (part.material.sway != ComponentsModule::Sway::None) {
				state.sway = part.entry;
				break;
			}
		}
		judge(shape);
		refresh(shape);
	}

	void SceneImpostors::judge(const uint32_t shape) {
		auto& state = *mShapes[shape];
		auto* meshes = MeshVaoRegistry::instance();
		uint64_t triangles = 0;
		for (const auto& part : state.source.parts) {
			const uint32_t coarsest = part.mesh.meshId + (std::max)(part.mesh.lodCount, 1u) - 1u;
			triangles += meshes->meshEntry(coarsest).indexCount / 3u;
		}
		Math::Vec3 centre;
		float radius = 0.f;
		sphereOf(state.source.lo, state.source.hi, centre, radius);
		state.eligible = !state.source.parts.empty() && radius > 0.f && triangles > static_cast<uint64_t>((std::max)(kTriangles, 0));
		state.triangles = static_cast<uint32_t>((std::min)(triangles, uint64_t{ UINT32_MAX }));
	}

	void SceneImpostors::clearShapes() {
		// Their parts are told again with their first copies: till then none is drawn as its impostor. Their frames stay.
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			if (mShapes[shape]) {
				mShapes[shape]->bound = false;
				refresh(shape);
			}
		}
	}

	void SceneImpostors::placed(const uint32_t shape, const Math::Mat4& transform) {
		if (shape >= mShapes.size() || !mShapes[shape]) {
			return;
		}
		auto& state = *mShapes[shape];
		if (!state.hemi) {
			return;
		}
		const Math::Vec3 up(transform[1]);
		const float size = Math::length(up);
		// Lying any other way up: its frames over the whole sphere from now on, made again.
		if (size > 0.f && up.y / size < kUpright) {
			state.hemi = false;
			state.measured = false;
			dropSlots(shape);
			refresh(shape);
		}
	}

	void SceneImpostors::mark(const Slot& slot, const uint32_t shape) {
		const uint32_t side = kCells >> slot.size;
		for (uint32_t y = slot.y; y < slot.y + side; ++y) {
			for (uint32_t x = slot.x; x < slot.x + side; ++x) {
				mCells[(size_t{ slot.layer } * kCells + y) * kCells + x] = shape;
			}
		}
	}

	void SceneImpostors::dropSlots(const uint32_t shape) {
		auto& state = *mShapes[shape];
		for (auto* slot : { &state.made, &state.pending }) {
			if (slot->layer != kNone && slot->layer < mLayerCount) {
				mark(*slot, kNone);
			}
			*slot = Slot{};
		}
		state.waiting = false;
		state.held = {};
		std::erase_if(mJobs, [shape](const Job& job) { return job.shape == shape; });
	}

	void SceneImpostors::refresh(const uint32_t shape) {
		const auto& state = *mShapes[shape];
		SfeTreeImpostor record{};
		Math::Vec3 centre;
		float radius = 0.f;
		sphereOf(state.source.lo, state.source.hi, centre, radius);
		record.centre[0] = centre.x;
		record.centre[1] = centre.y;
		record.centre[2] = centre.z;
		record.radius = radius;
		record.lo[0] = state.source.lo.x;
		record.lo[1] = state.source.lo.y;
		record.lo[2] = state.source.lo.z;
		record.hi[0] = state.source.hi.x;
		record.hi[1] = state.source.hi.y;
		record.hi[2] = state.source.hi.z;
		record.flags = state.hemi ? ImpostorRule::kSfeImpostorHemi : 0u;
		// What it was measured to stray by, the difference's scales in texels of the bake (renderModule/PictureMeasure.h);
		// till it is, as little as a texel of its finest frames.
		const float measured = state.measured ? PictureMeasure::straysBy(state.most, 2.f * radius / static_cast<float>(kBakeTexels),
			PictureMeasure::share()) : 0.f;
		record.best = state.eligible && state.bound && mReady ? ImpostorRule::sfeImpostorError(radius, measured) : 0.f;
		if (state.made.layer != kNone && state.bound && record.best > 0.f) {
			record.layer = state.made.layer;
			record.place = ImpostorRule::sfeImpostorPlace(state.made.size, state.made.x, state.made.y);
			record.error = ImpostorRule::sfeImpostorErrorAt(record.best, radius, state.made.size);
		}
		record.sway = state.sway;
		if (std::memcmp(&record, &mRecords[shape], sizeof(SfeTreeImpostor)) != 0) {
			mRecords[shape] = record;
			mDirty.emplace_back(shape, shape + 1);
		}
	}

	SceneImpostors::Slot SceneImpostors::takeSlot(const uint32_t size) {
		const uint32_t side = kCells >> size;
		const auto at = [&](const uint32_t layer, const uint32_t x, const uint32_t y) { return mCells[(size_t{ layer } * kCells + y) * kCells + x]; };
		// A free one, in the layer most taken and in it the quarter most taken: whole layers and quarters are kept for the
		// shapes that want them.
		Slot best;
		int bestScore = -1;
		for (uint32_t layer = 0; layer < mLayerCount; ++layer) {
			int taken = 0;
			for (uint32_t c = 0; c < kCells * kCells; ++c) {
				taken += mCells[size_t{ layer } * kCells * kCells + c] != kNone ? 1 : 0;
			}
			if (taken + side * side > kCells * kCells) {
				continue;
			}
			for (uint32_t y = 0; y < kCells; y += side) {
				for (uint32_t x = 0; x < kCells; x += side) {
					bool free = true;
					for (uint32_t v = y; v < y + side && free; ++v) {
						for (uint32_t u = x; u < x + side && free; ++u) {
							free = at(layer, u, v) == kNone;
						}
					}
					if (!free) {
						continue;
					}
					int quarter = 0;
					const uint32_t qx = x / 2 * 2;
					const uint32_t qy = y / 2 * 2;
					for (uint32_t v = qy; v < qy + 2; ++v) {
						for (uint32_t u = qx; u < qx + 2; ++u) {
							quarter += at(layer, u, v) != kNone ? 1 : 0;
						}
					}
					const int score = taken * 8 + quarter;
					if (score > bestScore) {
						bestScore = score;
						best = Slot{ layer, size, x, y };
					}
				}
			}
		}
		if (best.layer != kNone) {
			return best;
		}
		// Else one whose shapes were all wanted longest ago, none of them lately and none being made there; else, failing
		// that, one whose shapes are made finer than their share now (plan) or not wanted lately.
		const auto pendingAt = [&](const ShapeState& state, const uint32_t layer, const uint32_t x, const uint32_t y) {
			const auto& p = state.pending;
			const uint32_t pSide = kCells >> p.size;
			return p.layer == layer && x >= p.x && x < p.x + pSide && y >= p.y && y < p.y + pSide;
		};
		const auto overShare = [](const ShapeState& state) {
			return state.made.layer != kNone && (state.share >= kSizes || state.made.size < state.share);
		};
		uint64_t oldest = UINT64_MAX;
		for (uint32_t layer = 0; layer < mLayerCount; ++layer) {
			for (uint32_t y = 0; y < kCells; y += side) {
				for (uint32_t x = 0; x < kCells; x += side) {
					uint64_t newest = 0;
					bool free = true;
					for (uint32_t v = y; v < y + side && free; ++v) {
						for (uint32_t u = x; u < x + side && free; ++u) {
							const uint32_t shape = at(layer, u, v);
							if (shape == kNone) {
								continue;
							}
							const auto& state = *mShapes[shape];
							const bool stale = state.wanted + kKeepFrames < mFrame;
							free = !pendingAt(state, layer, u, v) && (stale || overShare(state));
							// One made finer than its share comes after every one not wanted lately.
							newest = (std::max)(newest, stale ? state.wanted : mFrame + state.wanted);
						}
					}
					if (free && newest < oldest) {
						oldest = newest;
						best = Slot{ layer, size, x, y };
					}
				}
			}
		}
		if (best.layer == kNone) {
			return best;
		}
		// Those shapes' places let go of whole, which may be more than the one taken.
		for (uint32_t v = best.y; v < best.y + side; ++v) {
			for (uint32_t u = best.x; u < best.x + side; ++u) {
				const uint32_t shape = at(best.layer, u, v);
				if (shape == kNone) {
					continue;
				}
				auto& state = *mShapes[shape];
				mark(state.made, kNone);
				state.made = Slot{};
				refresh(shape);
			}
		}
		return best;
	}

	namespace ImpostorShare {
		static_assert(kSizes == ImpostorRule::kSfeImpostorSizes, "the sizes of place are the GPU's");

		uint64_t cellsOf(const uint32_t size) {
			return size < kSizes ? uint64_t{ kCells >> size } * (kCells >> size) : 0u;
		}

		uint64_t servedAt(const Demand& demand, const uint32_t size) {
			uint64_t served = 0;
			for (uint32_t s = size; s < kSizes; ++s) {
				served += demand.copiesAt[s];
			}
			return served;
		}

		uint64_t savedAt(const Demand& demand, const uint32_t size) {
			return servedAt(demand, size) * (std::max)(demand.weight, 1u);
		}

		uint64_t sharpPixelsAt(const Demand& demand, const uint32_t size) {
			uint64_t pixels = 0;
			for (uint32_t s = size; s < kSizes; ++s) {
				const uint64_t across = ImpostorRule::kSfeImpostorTexels >> s;
				pixels += uint64_t{ demand.sharpAt[s] } * across * across;
			}
			return pixels;
		}

		std::vector<uint32_t> share(const std::span<const Demand> demands, const uint64_t cells) {
			std::vector<uint32_t> shares(demands.size(), kSizes);
			struct Step {
				double worth = 0.0;
				uint32_t shape = 0;
				uint32_t from = kSizes;
				uint32_t to = kSizes;
			};
			const auto lesser = [](const Step& a, const Step& b) { return a.worth != b.worth ? a.worth < b.worth : a.shape > b.shape; };
			// Steps finer by what each gains a cell, the best taken while it fits: a shape's best step finer than `from`
			// costing no more than `most` cells, by `gain` -- `from`'s gain to its own -- queued; then taken, else its best
			// smaller one, and the next of the shape's after it. `given`: only the shapes given a place already.
			using Gain = uint64_t (*)(const Demand&, uint32_t);
			const auto run = [&](const Gain gain, uint64_t& left, const bool given) {
				std::priority_queue<Step, std::vector<Step>, decltype(lesser)> steps(lesser);
				const auto push = [&](const uint32_t shape, const uint32_t from, const uint64_t most) {
					const auto& demand = demands[shape];
					const uint64_t had = gain(demand, from);
					Step best;
					for (uint32_t to = 0; to < from; ++to) {
						const uint64_t cost = cellsOf(to) - cellsOf(from);
						const uint64_t more = gain(demand, to) - had;
						if (cost > most || more == 0) {
							continue;
						}
						const double worth = static_cast<double>(more) / (static_cast<double>(cost) * (demand.made == to ? 0.75 : 1.0));
						if (worth > best.worth) {
							best = Step{ worth, shape, from, to };
						}
					}
					if (best.to < kSizes) {
						steps.push(best);
					}
				};
				for (uint32_t shape = 0; shape < demands.size(); ++shape) {
					if (!given || shares[shape] < kSizes) {
						push(shape, shares[shape], left);
					}
				}
				while (!steps.empty()) {
					const Step step = steps.top();
					steps.pop();
					const uint64_t cost = cellsOf(step.to) - cellsOf(step.from);
					if (cost > left) {
						// No room for it: a smaller step may still fit.
						push(step.shape, step.from, left);
						continue;
					}
					left -= cost;
					shares[step.shape] = step.to;
					push(step.shape, step.to, left);
				}
			};
			uint64_t left = cells;
			// First the drawing saved: a copy served is one not drawn as its triangles.
			run(&savedAt, left, false);
			// The cells left once all drawing that can be saved is: places made finer for the pixels of the picture they make
			// as sharp as it, the most a cell first. A copy whose texel shows wider than a pixel is a smear where its
			// triangles had edges -- a fence's pickets 30 m off a grey band, two pixels a texel at 1080 lines, four at 2160.
			// Only a place already given: a shape no drawing is saved by has none.
			run(&sharpPixelsAt, left, true);
			return shares;
		}
	}

	void SceneImpostors::plan() {
		mPlanned = mFrame;
		mPlannedOn = mTakenOn;
		std::vector<ImpostorShare::Demand> demands(mShapes.size());
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			const auto* state = mShapes[shape].get();
			if (state && state->bound && state->eligible && state->need < kSizes && state->wanted > 0 && state->wanted + kKeepFrames >= mFrame) {
				demands[shape].copiesAt = state->copiesAt;
				demands[shape].sharpAt = state->sharpAt;
				demands[shape].weight = state->triangles;
				demands[shape].made = state->made.layer != kNone ? state->made.size : kSizes;
			}
		}
		const auto shares = ImpostorShare::share(demands, uint64_t{ mLayerCount } * kCells * kCells);
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			if (mShapes[shape]) {
				mShapes[shape]->share = shares[shape];
			}
		}

		// The report: the finest size any copy of a shape wants shown at, and the finest any wants for its sharpness.
		std::lock_guard lock(gAtlas.mutex);
		gAtlas.cells = uint64_t{ mLayerCount } * kCells * kCells;
		gAtlas.layers = mLayerCount;
		gAtlas.given = gAtlas.made = gAtlas.allShown = gAtlas.allSharp = gAtlas.sharpPixels = gAtlas.sharpWanted = 0;
		gAtlas.shapes = {};
		gAtlas.measured = 0;
		gAtlas.byTexels = {};
		gAtlas.parallax = {};
		gAtlas.parallaxSaved = {};
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			const auto* state = mShapes[shape].get();
			if (!state || !state->measured || !state->bound) {
				continue;
			}
			const float texel = ImpostorRule::sfeImpostorTexelError(mRecords[shape].radius, 0u);
			const float by = texel > 0.f ? mRecords[shape].best / texel : 0.f;
			const float bounds[5] = { 1.f, 1.5f, 2.f, 3.f, 4.f };
			uint32_t bucket = 0;
			while (bucket < 5 && by > bounds[bucket] * 1.0001f) {
				++bucket;
			}
			++gAtlas.byTexels[bucket];
			++gAtlas.measured;
			const float radius = mRecords[shape].radius;
			const float apart = PictureMeasure::straysBy(state->most, 2.f * radius / static_cast<float>(kBakeTexels), PictureMeasure::share());
			const float within = texel > 0.f ? apart / texel : 0.f;
			size_t at = 0;
			while (at < AtlasReport::kParallax.size() && within > AtlasReport::kParallax[at] * 1.0001f) {
				++at;
			}
			++gAtlas.parallax[at];
			gAtlas.parallaxSaved[at] += ImpostorShare::savedAt(demands[shape], 0);
		}
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			const auto& demand = demands[shape];
			if (mShapes[shape] && mShapes[shape]->made.layer != kNone) {
				gAtlas.made += ImpostorShare::cellsOf(mShapes[shape]->made.size);
			}
			uint32_t shown = kSizes;
			uint32_t sharp = kSizes;
			for (uint32_t s = kSizes; s-- > 0;) {
				shown = demand.copiesAt[s] > 0 ? s : shown;
				sharp = demand.sharpAt[s] > 0 ? s : sharp;
			}
			if (shown == kSizes) {
				continue;
			}
			++gAtlas.shapes[shares[shape]];
			gAtlas.given += ImpostorShare::cellsOf(shares[shape]);
			gAtlas.allShown += ImpostorShare::cellsOf(shown);
			gAtlas.allSharp += ImpostorShare::cellsOf((std::min)(shown, sharp));
			gAtlas.sharpPixels += shares[shape] < kSizes ? ImpostorShare::sharpPixelsAt(demand, shares[shape]) : 0u;
			gAtlas.sharpWanted += ImpostorShare::sharpPixelsAt(demand, 0);
		}
	}

	void SceneImpostors::frame() {
		SFE_PROFILE_ZONE("Scene impostors");
		++mFrame;
		// The numbers changed: every shape judged again; the layers' count, every impostor made again.
		const uint32_t layers = static_cast<uint32_t>(std::clamp(kLayers, 1, 1024));
		if (layers != mLayerCount) {
			for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
				if (mShapes[shape]) {
					dropSlots(shape);
				}
			}
			mCells.assign(size_t{ layers } * kCells * kCells, kNone);
			mLayerCount = layers;
			mJobs.clear();
			mMade.clear();
		}
		const bool rejudge = kTriangles != mTriangles;
		mTriangles = kTriangles;
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			if (mShapes[shape]) {
				if (rejudge) {
					judge(shape);
				}
				refresh(shape);
			}
		}
		// Those the device made and measured since: in their new place, their old one let go of, straying by what they were
		// measured to. One made by a job since given up (its shape's parts changed, its place taken back) is no longer it.
		for (const auto& made : mMade) {
			const Slot slot{ made.layer, made.size, made.x, made.y };
			const uint32_t shape = made.shape;
			if (shape < mShapes.size() && mShapes[shape] && mShapes[shape]->pending == slot && mShapes[shape]->job == made.job
				&& slot.layer != kNone) {
				auto& state = *mShapes[shape];
				if (state.made.layer != kNone) {
					mark(state.made, kNone);
				}
				state.made = slot;
				state.pending = Slot{};
				state.measured = true;
				state.most = made.most;
				refresh(shape);
			}
		}
		mMade.clear();
		// What the walks told of last: each shape wanted, the size of place wanted and the nearest it was wanted at.
		if (mTold) {
			mTold = false;
			mTakenOn = mToldOn;
			const size_t count = (std::min)(mWords.size(), mShapes.size());
			for (size_t shape = 0; shape < count; ++shape) {
				const uint32_t size = ImpostorRule::sfeImpostorWantedSize(mWords[shape]);
				if (size >= kSizes || !mShapes[shape]) {
					continue;
				}
				auto& state = *mShapes[shape];
				state.wanted = mFrame;
				state.need = size;
				for (uint32_t s = 0; s < kSizes; ++s) {
					const size_t at = size_t{ shape } * ImpostorRule::kSfeImpostorCounts + s;
					state.copiesAt[s] = at < mCounts.size() ? mCounts[at] : 0u;
					state.sharpAt[s] = at + kSizes < mCounts.size() ? mCounts[at + kSizes] : 0u;
				}
				const uint32_t bits = ImpostorRule::sfeImpostorWantedDepthBits(mWords[shape]);
				std::memcpy(&state.depth, &bits, sizeof(float));
			}
		}
		if (!mReady) {
			mLeft = 0;
			mLeftTakesIn = mTakenOn;
			for (const auto& state : mShapes) {
				mLeft += state && state->bound && state->eligible && state->wanted > 0 && state->wanted + 2 >= mFrame ? 1 : 0;
			}
			return;
		}

		// Those whose textures are as fine as they are drawn now are made, the nearest first, as many a frame as allowed.
		const size_t most = static_cast<size_t>(std::clamp(kBakes, 1, static_cast<int>(kMostJobs)));
		std::vector<uint32_t> waiting;
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			if (mShapes[shape] && mShapes[shape]->waiting) {
				waiting.push_back(shape);
			}
		}
		std::sort(waiting.begin(), waiting.end(), [&](const uint32_t a, const uint32_t b) { return mShapes[a]->depth < mShapes[b]->depth; });
		size_t started = 0;
		for (const uint32_t shape : waiting) {
			if (started >= most) {
				break;
			}
			auto& state = *mShapes[shape];
			if (!state.held.ready() || !state.levels.ready()) {
				continue;
			}
			bool live = true;
			for (const auto& part : state.source.parts) {
				live = live && texturesLive(part.material.materials);
			}
			if (!live) {
				mark(state.pending, kNone);
				state.pending = Slot{};
				state.waiting = false;
				state.held = {};
				state.levels = {};
				state.failed = mFrame;
				continue;
			}
			Job job = jobOf(shape);
			job.textures = std::move(state.held);
			job.levels = std::move(state.levels);
			job.id = ++mJobIds;
			state.job = job.id;
			mJobs.push_back(std::move(job));
			state.waiting = false;
			++started;
		}

		if (mPlanned == 0 || mFrame >= mPlanned + kPlanFrames) {
			plan();
		}

		// Those wanted finer than they are made: a place of their share each, their textures held, those whose share saves
		// most drawing first, then the nearest.
		std::vector<uint32_t> wanted;
		size_t placed = 0;
		for (uint32_t shape = 0; shape < mShapes.size(); ++shape) {
			const auto* state = mShapes[shape].get();
			placed += state && state->pending.layer != kNone ? 1 : 0;
			if (state && state->bound && state->eligible && state->pending.layer == kNone && state->share < kSizes
				&& (state->made.layer == kNone || state->made.size > state->share) && state->wanted + 2 >= mFrame && state->wanted > 0
				&& (state->failed == 0 || state->failed + kRetryFrames < mFrame)) {
				wanted.push_back(shape);
			}
		}
		std::sort(wanted.begin(), wanted.end(), [&](const uint32_t a, const uint32_t b) {
			const uint64_t x = ImpostorShare::savedAt({ mShapes[a]->copiesAt, mShapes[a]->triangles }, mShapes[a]->share);
			const uint64_t y = ImpostorShare::savedAt({ mShapes[b]->copiesAt, mShapes[b]->triangles }, mShapes[b]->share);
			return x != y ? x > y : mShapes[a]->depth < mShapes[b]->depth;
		});
		const size_t room = most * 4 > waiting.size() ? most * 4 - waiting.size() : 0;
		size_t given = 0;
		// A size none was found of stays so for the rest of the frame: what is free or let go of changes only by what is
		// given here.
		std::array<bool, kSizes> full{};
		size_t i = 0;
		for (; i < wanted.size() && given < room; ++i) {
			auto& state = *mShapes[wanted[i]];
			// Its share, else as fine a place as is left, coarser than its share but finer than it has.
			Slot slot;
			const uint32_t has = state.made.layer != kNone ? state.made.size : kSizes;
			for (uint32_t size = state.share; size < has && slot.layer == kNone; ++size) {
				if (!full[size]) {
					slot = takeSlot(size);
					full[size] = slot.layer == kNone;
				}
			}
			if (std::all_of(full.begin(), full.end(), [](const bool f) { return f; })) {
				// None left of any size: the rest wait for a place let go of, which only the views wanting less frees.
				i = wanted.size();
				break;
			}
			if (slot.layer == kNone) {
				continue;
			}
			mark(slot, wanted[i]);
			state.pending = slot;
			state.waiting = true;
			++given;
			Math::Vec3 centre;
			float radius = 0.f;
			sphereOf(state.source.lo, state.source.hi, centre, radius);
			// Its textures as finely as the bake's pixels show them, a frame across its sphere.
			const float perMetre = radius > 0.f ? static_cast<float>(kBakeTexels) / (2.f * radius) : 0.f;
			std::vector<AssetsModule::TextureStreaming::Drawn> drawn;
			for (const auto& part : state.source.parts) {
				drawn.push_back({ part.entry, perMetre * MeshVaoRegistry::instance()->meshEntry(part.mesh.meshId).uvMetres, perMetre });
			}
			state.held = AssetsModule::TextureStreaming::Held(drawn);
			std::vector<std::pair<uint32_t, uint32_t>> levels;
			for (const auto& part : state.source.parts) {
				levels.emplace_back(part.mesh.meshId, bakeLevel(*MeshVaoRegistry::instance(), part, radius));
			}
			state.levels = MeshStreaming::Held(std::move(levels));
		}
		// Those in a place not made yet, the ones given one now among them, and those the frame's few did not reach: by the
		// shares of the last plan, whose walks it takes in.
		mLeft = placed + given + (wanted.size() - i);
		mLeftTakesIn = mPlannedOn;
	}

	SceneImpostors::Job SceneImpostors::jobOf(const uint32_t shape) const {
		const auto& state = *mShapes[shape];
		Job job;
		job.shape = shape;
		job.slot = state.pending;
		Math::Vec3 centre;
		float radius = 0.f;
		sphereOf(state.source.lo, state.source.hi, centre, radius);
		job.push.sphere[0] = centre.x;
		job.push.sphere[1] = centre.y;
		job.push.sphere[2] = centre.z;
		job.push.sphere[3] = radius;
		job.push.flags = state.hemi ? ImpostorRule::kSfeImpostorHemi : 0u;
		auto* meshes = MeshVaoRegistry::instance();
		// Each part at the coarsest level that strays from it by no more than half a texel of the bake, held on the device
		// since its place was taken (levels).
		for (const auto& part : state.source.parts) {
			const uint32_t level = bakeLevel(*meshes, part, radius);
			Job::Part out;
			out.level = part.mesh.meshId + level;
			out.entry = part.entry;
			out.part = part.part;
			out.materials = part.material.materials;
			if (meshes->meshEntry(out.level).indexCount > 0) {
				job.parts.push_back(std::move(out));
			}
		}
		return job;
	}

	void SceneImpostors::told(const std::span<const uint32_t> words, const std::span<const uint32_t> counts, const uint64_t frame) {
		mWords.assign(words.begin(), words.end());
		mCounts.assign(counts.begin(), counts.end());
		mToldOn = frame;
		mTold = true;
	}

	void SceneImpostors::upload() {
		auto* rhi = device();
		if (mReady) {
			fitAtlas();
		}
		const size_t count = mRecords.size();
		bool all = mAllDirty;
		if (!mRecordBuffer || count > mRecordCapacity) {
			if (mRecordBuffer) {
				rhi->destroyBuffer(mRecordBuffer);
			}
			mRecordCapacity = (std::max)(count + count / 4, size_t{ 64 });
			BufferDesc desc;
			desc.size = mRecordCapacity * sizeof(SfeTreeImpostor);
			desc.usage = BufferUsage::Storage;
			desc.debugName = "Scene impostors";
			desc.always = "far things are drawn by them every frame";
			mRecordBuffer = rhi->createBuffer(desc);
			all = true;
		}
		if (all) {
			if (count > 0) {
				rhi->updateBuffer(mRecordBuffer, 0, count * sizeof(SfeTreeImpostor), mRecords.data());
			}
		}
		else {
			std::sort(mDirty.begin(), mDirty.end());
			for (const auto& [first, last] : mDirty) {
				if (first < count) {
					const size_t end = (std::min)(static_cast<size_t>(last), count);
					rhi->updateBuffer(mRecordBuffer, first * sizeof(SfeTreeImpostor), (end - first) * sizeof(SfeTreeImpostor), &mRecords[first]);
				}
			}
		}
		mDirty.clear();
		mAllDirty = false;
		mSent = mRecords;
	}

	void SceneImpostors::bake(const CommandListHandle cmd) {
		auto* rhi = device();
		carryAtlas(cmd);
		// The sets of the parts made a few frames ago, done with.
		const uint32_t slots = frameSlots();
		++mDeviceFrame;
		while (!mSpentSets.empty() && mSpentSets.front().first + slots + 1 <= mDeviceFrame) {
			rhi->freeDescriptorSet(mSpentSets.front().second);
			mSpentSets.erase(mSpentSets.begin());
		}
		// What this slot measured when it was last recorded, its frame done by now: those impostors made, each straying by the
		// most of its ways.
		if (mMeasureSlots.size() < slots) {
			mMeasureSlots.resize(slots);
		}
		auto& measures = mMeasureSlots[frameSlot()];
		if (!measures.jobs.empty()) {
			if (const auto* words = static_cast<const float*>(rhi->mapBuffer(measures.buffer, MapMode::Read))) {
				for (size_t j = 0; j < measures.jobs.size(); ++j) {
					Measured made = measures.jobs[j];
					for (uint32_t way = 0; way < kTests; ++way) {
						for (uint32_t scale = 0; scale < kScales; ++scale) {
							const float v = words[(j * kTests + way) * kScales + scale];
							made.most[scale] = (std::max)(made.most[scale], std::isfinite(v) ? v : 1.f);
						}
					}
					mMade.push_back(made);
				}
				rhi->unmapBuffer(measures.buffer);
			}
			measures.jobs.clear();
		}
		// Those whose layer the atlas holds first, the others left for when it does.
		std::vector<Job> now, later;
		now.reserve(mJobs.size());
		for (auto& job : mJobs) {
			(job.slot.layer < mAtlas.layers ? now : later).push_back(std::move(job));
		}
		const size_t held = now.size();
		mJobs = std::move(now);
		std::move(later.begin(), later.end(), std::back_inserter(mJobs));
		if (held == 0 || !mReady || !bakePipeline()) {
			return;
		}
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const auto frameSet = renderSystem ? renderSystem->frameSetHandle() : DescriptorSetHandle{};
		if (!frameSet) {
			return;
		}
		if (!measures.buffer) {
			BufferDesc desc;
			desc.size = size_t{ kMostJobs } * kTests * kScales * sizeof(float);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::Read;
			desc.debugName = "Impostors measured";
			desc.always = "what is far is measured by it as the camera goes";
			measures.buffer = rhi->createBuffer(desc);
			measures.set = rhi->allocateDescriptorSet(mMeasureLayout);
		}
		const auto& shop = mWorkshop.use([this] { return makeWorkshop(); });
		if (!shop.target || !shop.blocks || !shop.pack) {
			return;
		}
		rhi->updateDescriptorSets({
			{ .set = measures.set, .binding = 0, .images{ { shop.colour, mMeasureSampler } } },
			{ .set = measures.set, .binding = 1, .images{ { shop.shape, mMeasureSampler } } },
			{ .set = measures.set, .binding = 2, .buffers{ { measures.buffer, 0, 0 } } },
		});
		SFE_PROFILE_ZONE("Impostors made");
		rhi->cmdBeginRegion(cmd, "Impostors made");
		auto* meshes = MeshVaoRegistry::instance();
		// As many as a slot's measures have room for; the rest the next frame.
		const size_t count = (std::min)(held, size_t{ kMostJobs });
		for (size_t j = 0; j < count; ++j) {
			const Job& job = mJobs[j];
			// What the last one read of the bake, before it is written again.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::ColorAttachmentOutput,
				AccessMask::ShaderRead, AccessMask::ColorAttachmentWrite });
			RenderPassBeginInfo begin;
			begin.renderPass = mBakePass;
			begin.framebuffer = shop.target;
			begin.width = static_cast<int>(kBakeTexels);
			begin.height = static_cast<int>(kBakeTexels);
			rhi->cmdBeginRenderPass(cmd, begin);
			rhi->cmdBindPipeline(cmd, mBakePipeline);
			meshes->bindVertexBuffers(cmd);
			rhi->cmdBindIndexBuffer(cmd, meshes->indexBuffer(), IndexType::Uint32, 0);
			for (const auto& part : job.parts) {
				const auto set = rhi->allocateDescriptorSet(mTextureLayout);
				rhi->updateDescriptorSets(materialTextureWrites(set, part.materials));
				mSpentSets.emplace_back(mDeviceFrame, set);
				const std::array<DescriptorSetHandle, 2> sets = { frameSet, set };
				rhi->cmdBindDescriptorSets(cmd, mBakePipeline, 0, sets.data(), 2);
				UserFrameSet::instance().bind(cmd, mBakePipeline);
				SfeImpostorBake push = job.push;
				push.material = part.entry;
				push.part = part.part;
				rhi->cmdPushConstants(cmd, mBakePipeline, ShaderStage::Vertex | ShaderStage::Fragment, &push, sizeof(push));
				// Its frames, then the ways it is measured from.
				const auto entry = meshes->drawnEntry(part.level);
				rhi->cmdDrawIndexed(cmd, entry.indexCount, kBakeLayers, entry.firstIndex, static_cast<int32_t>(entry.firstVertex), 0);
			}
			rhi->cmdEndRenderPass(cmd);
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::ColorAttachmentOutput, PipelineStage::Compute, AccessMask::ColorAttachmentWrite,
				AccessMask::ShaderRead });
			rhi->cmdGpuMark(cmd, "impostors drawn", false);
			// Measured against its triangles from each way.
			const uint32_t place = static_cast<uint32_t>(measures.jobs.size());
			rhi->cmdBindPipeline(cmd, mMeasurePipeline);
			rhi->cmdBindDescriptorSets(cmd, mMeasurePipeline, 0, &measures.set, 1);
			SfeImpostorMeasure measure{};
			measure.first = place * kTests * kScales;
			measure.flags = job.push.flags;
			rhi->cmdPushConstants(cmd, mMeasurePipeline, ShaderStage::Compute, &measure, sizeof(measure));
			rhi->cmdDispatch(cmd, kTests, 1, 1);
			Measured made;
			made.shape = job.shape;
			made.layer = job.slot.layer;
			made.size = job.slot.size;
			made.x = job.slot.x;
			made.y = job.slot.y;
			made.job = job.id;
			measures.jobs.push_back(made);
			// Each of its place's levels from the bake, packed, and then into that place alone.
			const Slot& slot = job.slot;
			std::array<std::array<TextureCopy, kLevels>, 3> copies{};
			uint32_t levels = 0;
			rhi->cmdBindPipeline(cmd, mPackPipeline);
			rhi->cmdBindDescriptorSets(cmd, mPackPipeline, 0, shop.pack.address(), 1);
			SfeImpostorPack pack{};
			pack.frameTexels = kTexels >> slot.size;
			pack.bakeTexels = kBakeTexels;
			pack.levels = kLevels - slot.size;
			pack.apart = kAtlasBlocks;
			rhi->cmdPushConstants(cmd, mPackPipeline, ShaderStage::Compute, &pack, sizeof(pack));
			rhi->cmdDispatch(cmd, kPackGroups, kPackGroups, 1);
			for (uint32_t level = 0; level + slot.size < kLevels; ++level, ++levels) {
				const Corner corner = levelBlocks(level);
				const uint32_t blocks = (kAtlasBlocks >> slot.size) >> level;
				for (uint32_t picture = 0; picture < 3; ++picture) {
					copies[picture][level] = { .srcX = corner.x, .srcY = corner.y + picture * kAtlasBlocks, .dstLevel = level,
						.dstLayer = slot.layer, .dstX = slot.x * (kCellTexels >> level), .dstY = slot.y * (kCellTexels >> level),
						.width = blocks, .height = blocks };
				}
			}
			rhi->cmdCopyTexture(cmd, shop.blocks, mAtlas.colour, copies[0].data(), levels);
			rhi->cmdCopyTexture(cmd, shop.blocks, mAtlas.shape, copies[1].data(), levels);
			rhi->cmdCopyTexture(cmd, shop.blocks, mAtlas.surface, copies[2].data(), levels);
			rhi->cmdGpuMark(cmd, "impostors measured and packed", false);
		}
		// The measures for the CPU when this slot comes round.
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Host, AccessMask::ShaderWrite, AccessMask::HostRead });
		rhi->cmdEndRegion(cmd);
		mJobs.erase(mJobs.begin(), mJobs.begin() + static_cast<std::ptrdiff_t>(count));
	}
}
