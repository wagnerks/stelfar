#include "GpuScene.h"

#include "renderModule/BufferRoom.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <limits>
#include <string>
#include <string_view>
#include <mutex>
#include <shared_mutex>
#include <tuple>
#include <unordered_map>

#include <json/writer.h>

#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/VertexStreams.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/OutlineComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "renderModule/DrawCensus.h"
#include "renderModule/EntityUser.h"
#include "core/Params.h"
#include "core/Pending.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "renderModule/PerFrame.h"
#include "renderModule/ShadowSweep.h"
#include "renderModule/GpuMaterialTable.h"
#include "renderModule/LodRule.h"
#include "renderModule/MaterialRules.h"
#include "renderModule/SceneClusters.h"
#include "renderModule/SceneCopies.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/BatchKind.h"
#include "renderModule/TerrainPatch.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render {
#include "../../bin/shaders/sfe_gpu_scene_steps.glsl"
#include "../../bin/shaders/sfe_gpu_pack.glsl"
	namespace {
		// The fewest pixels the eye sees change in the shadow views (SfeCullView::lodPixels).
		float& kShadowLodPixels = Params::value("Shadows", "lod pixels", 1.f, { .help = "The fewest pixels the eye sees change "
			"in the sun's shadow and the other shadow views, counted as Render/lod pixels are (a far cascade doubles it): "
			"smaller keeps the shadows' detail further.", .min = 0.25f, .max = 16.f });
		// And the widest a caster's piece may be there for a level that has none of it left (SfeCullView::lodLostPixels).
		float& kShadowLodLostPixels = Params::value("Shadows", "lod lost pixels", 1.f, { .help = "The widest a piece of a "
			"model may be in the sun's shadow and the other shadow views, in the texels of Shadows/lod pixels, for a coarser "
			"level that has none of it left to be drawn: smaller keeps thin branches' shadows further.", .min = 0.05f, .max = 16.f });
		bool& kTree = Params::value("Geometry", "tree", true, { .help = "Whether the copies drawn at any distance with no glass "
			"part (GpuScene::place, reach 0) go in the scene's tree, walked by the GPU a cell at a time and drawn as their voxels "
			"where those show within the error: off, in the lists as the rest, culled one by one." });
		bool& kOcclusion = Params::value("Geometry", "occlusion", true, { .help = "Whether the camera's view leaves out what "
			"its depth hides, in two phases: what it drew last frame first, then the rest against the depth of that "
			"(cullVisibleLastFrame, cullOccluded): off, everything in its frustum drawn in the first, to measure what leaving "
			"out the hidden saves." });
		bool& kClusterDraw = Params::value("Geometry", "clusterDraw", true, { .help = "Whether a group of meshes with clusters "
			"(made at load where Geometry/clusters asks) is drawn by them, each copy's clusters as fine as its size on screen asks, "
			"cluster by cluster, those out of the view, facing away or hidden left out (GpuScene::DrawGroup::clustered): off, "
			"each copy by its mesh's level, as to compare." });
		float& kStillSeconds = Params::value("Geometry", "stillSeconds", 1.f, { .help = "Seconds a placed copy drawn at any "
			"distance lies still after it moved before it goes back in the scene's tree: while it moves it is the lists', culled "
			"one by one, and the tree's cells are not made again under it every frame.", .min = 0.f, .max = 30.f });
		float& kLeastPixels = Params::value("Geometry", "leastPixels", 2.f, { .help = "The fewest pixels of the picture a copy "
			"spans across for the camera to draw it, in any form, and a cell of the scene's tree its largest copy for the walk to go "
			"into it: one smaller costs its mesh's vertices, or its cell's walk and voxels, for a speck. So the scene needs no "
			"distance of its own for anything small. Its shadow is the cascades' (Shadows/min texels); 0 draws every one.", .min = 0.f, .max = 8.f });
		float& kVoxelPixels = Params::value("Geometry", "voxelPixels", 2.f, { .help = "The pixels, on a screen 1080 lines high, "
			"the scene's voxels may err by: a copy or a cell of the scene's tree is drawn as voxels from where its voxels' edge "
			"shows no larger. Smaller keeps the triangles further.", .min = 0.25f, .max = 16.f });
		float& kVoxelTexels = Params::value("Geometry", "voxelTexels", 2.f, { .help = "The same in a shadow map's texels: a "
			"caster is drawn into a cascade as voxels from where their edge covers no more texels.", .min = 0.25f, .max = 16.f });
		// The error budget (GeometryBudget): off by default, the errors then the ones set above, as every comparison wants.
		float& kBudgetMs = Params::value("Geometry", "budgetMs", 0.f, { .help = "The GPU's milliseconds the passes drawing "
			"the scene's views (Geometry, CascadedShadow, SkyCover, PointLight) may take: over it every error they pick their "
			"levels and voxels by grows, under it shrinks back to its own. 0: off, the errors as set.", .min = 0.f, .max = 50.f });
		float& kBudgetMost = Params::value("Geometry", "budgetMost", 4.f, { .help = "The most the error budget grows the "
			"errors to, times their own: the floor of the look.", .min = 1.f, .max = 16.f });
		float& kBudgetDeadZone = Params::value("Geometry", "budgetDeadZone", 0.1f, { .help = "A share of Geometry/budgetMs "
			"either way the errors hold in, neither grown nor shrunk.", .min = 0.f, .max = 0.5f });
		float& kBudgetRate = Params::value("Geometry", "budgetRate", 1.f, { .help = "Octaves a second the error budget moves "
			"the errors by at most.", .min = 0.05f, .max = 8.f });

		// How far round the player's camera the near fade (sfeNearFaded) reaches what is drawn: SFE_NEAR_FADE (sfe.glsl) of
		// the near distance past the near plane, along the view, times the frustum's corner (at most 120 degrees each way),
		// and a margin for bounds a frame behind and what moves.
		float nearFadeReach(const float cameraNear) {
			constexpr float kNearFade = 0.2f;
			constexpr float kCorner = 2.5f;
			constexpr float kNearFadeMargin = 0.25f;
			return (1.f + kNearFade) * cameraNear * kCorner + kNearFadeMargin;
		}
	}

	namespace {

		constexpr uint32_t kLocalSize = 16;
		constexpr uint32_t kGlassLocalSize = 64;
		constexpr uint32_t kNeedLocalSize = 64;

		constexpr uint32_t kCommandStride = sizeof(SfeDrawCommand);

		void retire(const BufferHandle buffer) {
			if (!buffer) {
				return;
			}
			Engine::instance()->rhi()->destroyBuffer(buffer);
		}

		constexpr const char* kSceneFrom = "the scene is culled and drawn from it every frame"; // BufferDesc::always

		BufferHandle createBuffer(const size_t size, const BufferUsage usage, const CpuAccess access, const void* data, const char* name,
			const char* always = nullptr) {
			BufferDesc desc;
			desc.size = (std::max)(size, size_t{ 16 });
			desc.usage = usage;
			desc.cpuAccess = access;
			desc.debugName = name;
			desc.always = always;
			return Engine::instance()->rhi()->createBuffer(desc, data);
		}

		void setPlane(vec4& out, const FrustumModule::Plane& plane) {
			out = { plane.normal.x, plane.normal.y, plane.normal.z, plane.distance };
		}

		// The census of what the culls drew (DrawCensus.h). Armed by armDrawCensus; GpuScene::update turns the next frame's
		// culls into takes, each its commands copied out as the GPU left them and what each batch draws.
		struct CensusTake {
			GpuScene::List list = GpuScene::List::GBuffer;
			float texelsPerMetre = 0.f; // a shadow cascade's, 0 the camera's views
			uint32_t lodBias = 0;
			uint32_t batchCount = 0;
			uint32_t commands = 0; // both phases' for an occlusion cull: a batch's second at batchCount + its index
			BufferHandle copy;
			std::vector<uint32_t> mesh;              // a batch's mesh table entry; kCensusClusters a cluster pass's draw
			std::vector<ecss::EntityId> entity;      // a batch's first instance's entity, for its model's name
			std::vector<std::string> group;          // a batch's group: the shader it is drawn by, cut out or not
		};
		// A batch whose command the cluster pass writes (SceneClusters): its group's clusters drawn, of many meshes.
		constexpr uint32_t kCensusClusters = UINT32_MAX;
		struct Census {
			// A cull's commands to be copied out once its views' cluster passes have written theirs.
			struct Copy {
				BufferHandle from;
				BufferHandle to;
				size_t size = 0;
			};
			std::mutex mutex;
			bool armed = false;  // asked for: the next frame is taken
			bool taking = false; // this frame's culls are
			bool taken = false;  // a whole frame's were
			std::vector<CensusTake> takes;
			std::vector<Copy> copies;
		};
		Census& census() {
			static Census one;
			return one;
		}

		// The census's copies of the culls recorded since the last, after their cluster passes (SceneClusters::endViews).
		void copyCensus(const CommandListHandle cmd) {
			auto& c = census();
			std::lock_guard lock(c.mutex);
			if (c.copies.empty()) {
				return;
			}
			auto* rhi = Engine::instance()->rhi();
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Transfer, AccessMask::ShaderWrite, AccessMask::TransferRead });
			for (const auto& copy : c.copies) {
				rhi->cmdCopyBuffer(cmd, copy.from, copy.to, 0, 0, copy.size);
			}
			// The next cull writing these buffers waits for the copies.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Compute, AccessMask::TransferRead, AccessMask::ShaderWrite });
			c.copies.clear();
		}
	}

	void armDrawCensus() {
		auto& c = census();
		std::lock_guard lock(c.mutex);
		c.armed = true;
	}

	std::string readDrawCensus() {
		auto& c = census();
		std::lock_guard lock(c.mutex);
		if (c.armed || c.taking) {
			return "taking";
		}
		if (!c.taken) {
			return "no census taken: {\"take\": true} first";
		}
		auto* rhi = Engine::instance()->rhi();
		rhi->waitIdle();
		const auto table = MeshVaoRegistry::instance()->meshTable();
		auto& registry = ECSHandler::registry();
		std::unordered_map<ecss::EntityId, std::string> names;
		const auto nameOf = [&](const ecss::EntityId entity) -> const std::string& {
			auto it = names.find(entity);
			if (it == names.end()) {
				std::string name;
				if (const auto model = registry.pinComponent<const ComponentsModule::ModelComponent>(entity)) {
					name = model->mPath;
				}
				it = names.emplace(entity, name.empty() ? "entity " + std::to_string(entity) : name).first;
			}
			return it->second;
		};
		Json::Value out(Json::arrayValue);
		for (auto& take : c.takes) {
			const auto* commands = static_cast<const uint32_t*>(rhi->mapBuffer(take.copy, MapMode::Read));
			if (!commands) {
				continue;
			}
			// By model, mesh chain, level and group: instances, triangles, vertices.
			struct Row {
				std::string model;
				std::string group;
				uint32_t chain = 0;
				uint32_t level = 0;
				uint32_t triangles = 0; // one instance's
				uint64_t instances = 0;
				uint64_t vertices = 0;
			};
			std::unordered_map<std::string, Row> rows;
			uint64_t triangles = 0;
			uint64_t instances = 0;
			for (uint32_t i = 0; i < take.commands; ++i) {
				const uint32_t batch = i % take.batchCount;
				const uint32_t* command = commands + size_t{ i } * (kCommandStride / sizeof(uint32_t));
				const uint32_t drawn = command[1];
				// A group's clusters: one draw a phase, the triangles of every copy's clusters it picked, each corner a vertex
				// pulled.
				if (drawn != 0 && take.mesh[batch] == kCensusClusters) {
					auto& row = rows["clusters|" + take.group[batch]];
					row.model = "clusters";
					row.group = take.group[batch];
					row.triangles += command[0] / 3;
					row.instances = 1;
					row.vertices += command[0];
					triangles += command[0] / 3;
					continue;
				}
				if (drawn == 0 || take.mesh[batch] >= table.size()) {
					continue;
				}
				const auto& mesh = table[take.mesh[batch]];
				const uint32_t chain = take.mesh[batch] - mesh.lodIndex;
				const auto& model = nameOf(take.entity[batch]);
				auto& row = rows[model + '|' + std::to_string(chain) + '|' + std::to_string(mesh.lodIndex) + '|' + take.group[batch]];
				row.model = model;
				row.group = take.group[batch];
				row.chain = chain;
				row.level = mesh.lodIndex;
				row.triangles = command[0] / 3;
				row.instances += drawn;
				row.vertices += uint64_t{ drawn } * mesh.vertexCount;
				triangles += uint64_t{ drawn } * (command[0] / 3);
				instances += drawn;
			}
			rhi->unmapBuffer(take.copy);
			std::vector<const Row*> sorted;
			for (const auto& [key, row] : rows) {
				sorted.push_back(&row);
			}
			std::sort(sorted.begin(), sorted.end(), [](const Row* a, const Row* b) {
				return a->instances * a->triangles > b->instances * b->triangles;
			});
			Json::Value view;
			view["list"] = take.list == GpuScene::List::GBuffer ? "gbuffer" : take.list == GpuScene::List::Shadow ? "shadow" : "other";
			view["texelsPerMetre"] = take.texelsPerMetre;
			view["lodBias"] = take.lodBias;
			view["triangles"] = static_cast<Json::UInt64>(triangles);
			view["instances"] = static_cast<Json::UInt64>(instances);
			Json::Value list(Json::arrayValue);
			for (const auto* row : sorted) {
				Json::Value one;
				one["model"] = row->model;
				one["group"] = row->group;
				one["chain"] = row->chain;
				one["level"] = row->level;
				one["triangles"] = row->triangles;
				one["instances"] = static_cast<Json::UInt64>(row->instances);
				one["vertices"] = static_cast<Json::UInt64>(row->vertices);
				list.append(one);
			}
			view["rows"] = list;
			out.append(view);
		}
		for (const auto& take : c.takes) {
			retire(take.copy);
		}
		c.takes.clear();
		c.taken = false;
		Json::StreamWriterBuilder writer;
		writer["indentation"] = "";
		return Json::writeString(writer, out);
	}

	namespace {
		// The squares of the ground the copies' spots are kept by (GpuScene::mSquares), metres a side.
		constexpr float kSquare = 16.f;
		// A box over more squares than this is a wide one's (GpuScene::mWide): a building, a road's mesh, a lake.
		constexpr double kWideSquares = 64.0;
		int64_t squareKey(const int x, const int z) {
			return (static_cast<int64_t>(x) << 32) ^ static_cast<uint32_t>(z);
		}
		int squareOf(const float at) {
			return static_cast<int>(std::floor(at / kSquare));
		}
	}

	std::unique_ptr<SceneCopies> GpuScene::makeCopies() {
		// Asked for the copies in the tree alone, all of them placed (flushTree tells of one taken away as it goes).
		return std::make_unique<SceneCopies>([this](const uint32_t object) {
			const auto* placed = mPlaced.find(object);
			return placed ? placed->place.matrix() : Math::Mat4{ 1.f };
		});
	}

	GpuScene::GpuScene() : mCopies(makeCopies()), mClusters(std::make_unique<SceneClusters>()) {}

	GpuScene::~GpuScene() {
		// None once the engine has gone: its RHI took them with it.
		if (Singleton<Engine>::isAlive() && Engine::instance()->rhi()) {
			letGoOfDevice();
		}
	}

	ShaderModuleHandle GpuScene::keepModule(const ShaderModuleHandle module) {
		if (module) {
			mModules.push_back(module);
		}
		return module;
	}

	void GpuScene::letGoOfDevice() {
		auto* rhi = Engine::instance()->rhi();
		// The tree and the clusters whole, made anew by init: every copy goes back into the tree as the lists are built
		// again (rebuildAll, markDirty), its words and its bins with it.
		mCopies.reset();
		mClusters.reset();
		mPlaced.each([](ecss::EntityId, Placed& placed) { placed.inTree = false; });
		mTreeTouched.clear();
		for (auto& data : mLists) {
			retire(data.instances);
			retire(data.batches);
			data.instances = {};
			data.batches = {};
			data.instanceGpuCapacity = 0;
			data.batchGpuCapacity = 0;
			data.layoutSent = UINT64_MAX;
			data.clusterLayoutSent = UINT64_MAX;
		}
		retire(mReachBuffer);
		mReachBuffer = {};
		mReachCapacity = 0;
		mReachDirty.all();
		for (auto& slot : mNeedSlots) {
			retire(slot.work);
			retire(slot.need);
			for (const auto set : slot.sets) {
				if (set) {
					rhi->freeDescriptorSet(set);
				}
			}
		}
		mNeedSlots.clear();
		retire(mEmptyBuffer);
		mEmptyBuffer = {};
		for (auto* texture : { &mEmptyDepth, &mEmptyDepthArray }) {
			if (*texture) {
				rhi->destroyTexture(*texture);
			}
			*texture = {};
		}
		if (mEmptySampler) {
			rhi->destroySampler(mEmptySampler);
		}
		mEmptySampler = {};
		for (auto* pipeline : { &mCullPipeline, &mPackCountPipeline, &mPackPipeline, &mHizPipeline, &mGlassPipeline, &mNeedPipeline }) {
			if (*pipeline) {
				rhi->destroyGraphicsPipeline(*pipeline);
			}
			*pipeline = {};
		}
		for (auto* layout : { &mCullLayout, &mPackLayout, &mHizLayout, &mGlassLayout, &mNeedLayout }) {
			if (*layout) {
				rhi->destroyDescriptorSetLayout(*layout);
			}
			*layout = {};
		}
		for (const auto module : mModules) {
			rhi->destroyShaderModule(module);
		}
		mModules.clear();
		// The registry's, not this one's.
		mMeshes = {};
		// Every list built again from the world on the next update, into buffers made for them.
		markDirty();
	}

	GpuScene::View::View(View&& other) noexcept : ViewState(std::exchange(static_cast<ViewState&>(other), {})), IdleKept(kViewName) {
		used();
	}

	GpuScene::View::~View() {
		release();
	}

	void GpuScene::View::letGoOf() {
		// How coarse it is drawn is its pass's, not the device's.
		const uint32_t bias = lodBias;
		release();
		lodBias = bias;
	}

	GpuScene::View& GpuScene::View::operator=(View&& other) noexcept {
		if (this != &other) {
			release();
			static_cast<ViewState&>(*this) = std::exchange(static_cast<ViewState&>(other), {});
			used();
		}
		return *this;
	}

	void GpuScene::View::release() {
		// None once the engine has gone: its RHI took them with it.
		auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		if (!rhi) {
			return;
		}
		for (const auto buffer : { visible, commands, culled, keys, lastVisible, pyramid, counts, stretchSums }) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		for (const auto* list : { &params, &packParams, &screenBoxes }) {
			for (const auto buffer : *list) {
				if (buffer) {
					rhi->destroyBuffer(buffer);
				}
			}
		}
		for (const auto* list : { &sets, &pyramidSets, &packSets }) {
			for (const auto set : *list) {
				if (set) {
					rhi->freeDescriptorSet(set);
				}
			}
		}
		static_cast<ViewState&>(*this) = {};
	}

	void GpuScene::init() {
		auto* rhi = Engine::instance()->rhi();
		if (!mCopies) {
			mCopies = makeCopies();
		}
		if (!mClusters) {
			mClusters = std::make_unique<SceneClusters>();
		}
		DescriptorSetLayoutDesc layout;
		layout.bindings = {
			{ 1, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 2, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 26, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 27, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 28, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 29, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 30, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 31, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 32, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 33, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 39, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 34, DescriptorType::StorageBuffer, ShaderStage::Compute },
		};
		mCullLayout = rhi->createDescriptorSetLayout(layout);
		ComputePipelineDesc desc;
		desc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/gpu_cull.cs"));
		desc.descriptorSetLayouts = { mCullLayout };
		mCullPipeline = rhi->createComputePipeline(desc);
		DescriptorSetLayoutDesc packLayout;
		packLayout.bindings = {
			{ 30, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 34, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 35, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 36, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 37, DescriptorType::StorageBuffer, ShaderStage::Compute },
		};
		mPackLayout = rhi->createDescriptorSetLayout(packLayout);
		ComputePipelineDesc packDesc;
		packDesc.descriptorSetLayouts = { mPackLayout };
		packDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/gpu_pack_count.cs"));
		mPackCountPipeline = rhi->createComputePipeline(packDesc);
		packDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/gpu_pack.cs"));
		mPackPipeline = rhi->createComputePipeline(packDesc);
		mEmptyBuffer =createBuffer(16, BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene empty");

		DescriptorSetLayoutDesc hizLayout;
		hizLayout.bindings = {
			{ 1, DescriptorType::CombinedImageSampler, ShaderStage::Compute },
			{ 2, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 3, DescriptorType::CombinedImageSampler, ShaderStage::Compute },
		};
		mHizLayout = rhi->createDescriptorSetLayout(hizLayout);
		ComputePipelineDesc hizDesc;
		hizDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/hiz.cs"));
		hizDesc.descriptorSetLayouts = { mHizLayout };
		hizDesc.pushConstantSize = sizeof(SfeHizStep);
		mHizPipeline = rhi->createComputePipeline(hizDesc);

		TextureDesc emptyDepth;
		emptyDepth.width = 1;
		emptyDepth.height = 1;
		emptyDepth.format = TextureFormat::DEPTH_COMPONENT32;
		emptyDepth.usage = TextureUsage::Sampled | TextureUsage::DepthStencilAttachment;
		emptyDepth.debugName = "Scene empty depth";
		mEmptyDepth = rhi->createTexture(emptyDepth);
		emptyDepth.dimension = TextureDimension::Array;
		emptyDepth.arrayLayers = 1;
		mEmptyDepthArray = rhi->createTexture(emptyDepth);
		SamplerDesc emptySampler;
		emptySampler.minFilter = FilterMode::Nearest;
		emptySampler.magFilter = FilterMode::Nearest;
		mEmptySampler = rhi->createSampler(emptySampler);

		DescriptorSetLayoutDesc glassLayout;
		glassLayout.bindings = {
			{ 1, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 2, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 26, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 27, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 29, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 30, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 31, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 32, DescriptorType::StorageBuffer, ShaderStage::Compute },
		};
		mGlassLayout = rhi->createDescriptorSetLayout(glassLayout);
		ComputePipelineDesc glassDesc;
		glassDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/gpu_glass.cs"));
		glassDesc.descriptorSetLayouts = { mGlassLayout };
		glassDesc.pushConstantSize = sizeof(SfeGlassStep);
		mGlassPipeline = rhi->createComputePipeline(glassDesc);

		DescriptorSetLayoutDesc needLayout;
		needLayout.bindings = {
			{ 1, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 2, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 26, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 27, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 28, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 34, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 40, DescriptorType::StorageBuffer, ShaderStage::Compute },
			{ 41, DescriptorType::StorageBuffer, ShaderStage::Compute },
		};
		mNeedLayout = rhi->createDescriptorSetLayout(needLayout);
		ComputePipelineDesc needDesc;
		needDesc.compute = keepModule(rhi->loadShader(ShaderStage::Compute, "shaders/gpu_need.cs"));
		needDesc.descriptorSetLayouts = { mNeedLayout };
		needDesc.pushConstantSize = sizeof(SfeNeedStep);
		mNeedPipeline = rhi->createComputePipeline(needDesc);
		mCopies->init();
		mClusters->init();
	}

	void GpuScene::update(GpuMaterialTable& materials) {
		mMaterials = &materials;
		// A part asked for whose pipelines are not made on this device -- not yet (OpenGL makes them where its context is),
		// or never, a shader the device takes no build of -- is left off and what it would draw drawn as without it: said
		// once, with the shader.
		const auto usable = [](const bool asked, const RenderHardwareInterface::PipelineMade made, const char* notMade, bool& said,
			const char* part, const char* without) {
			if (asked && made == RenderHardwareInterface::PipelineMade::Failed && !said) {
				said = true;
				LogsModule::Logger::LOG_WARNING("GpuScene: %s is off on this device: %s is not made; %s", part, notMade ? notMade : "a pipeline", without);
			}
			return asked && made == RenderHardwareInterface::PipelineMade::Made;
		};
		// The tree turned on or off: every copy built again where it goes now.
		const char* notMade = nullptr;
		const auto treeMade = mCopies->made(&notMade);
		const bool tree = usable(kTree, treeMade, notMade, mTreeRefusalSaid, "the scene's tree", "its copies are culled one by one");
		if (tree != mTreeOn) {
			mTreeOn = tree;
			markDirty();
		}
		// The same for the groups drawn by their clusters.
		notMade = nullptr;
		const auto clustersMade = mClusters->made(&notMade);
		const bool clusters = usable(kClusterDraw, clustersMade, notMade, mClustersRefusalSaid, "drawing by clusters", "its groups are drawn whole");
		if (clusters != mClustersOn) {
			mClustersOn = clusters;
			markDirty();
		}
		{
			// The census (DrawCensus.h): a frame's culls taken whole, from this update to the next.
			auto& c = census();
			std::lock_guard lock(c.mutex);
			if (c.taking) {
				c.taking = false;
				c.taken = true;
			}
			if (c.armed) {
				for (const auto& take : c.takes) {
					retire(take.copy);
				}
				c.takes.clear();
				c.armed = false;
				c.taking = true;
				c.taken = false;
			}
		}
		std::vector<ecss::EntityId> pending;
		std::vector<ecss::EntityId> bones;
		std::vector<ecss::EntityId> bounds;
		{
			std::lock_guard lock(mPendingMutex);
			pending.swap(mPending);
			bones.swap(mPendingBones);
			bounds.swap(mPendingBounds);
		}
		// Of those told of a pose, only the ones whose instances carry another bone offset than their range's now: the
		// rest would be taken out and put back as they were (~90 animated entities a frame, ~0.85 ms).
		if (!bones.empty()) {
			std::sort(bones.begin(), bones.end());
			bones.erase(std::unique(bones.begin(), bones.end()), bones.end());
			auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
			for (const auto entity : bones) {
				const auto it = mEntityRefs.find(entity);
				if (it == mEntityRefs.end() || it->second.empty() || !renderSystem) {
					pending.push_back(entity);
					continue;
				}
				const auto& ref = it->second.front();
				const auto& data = mLists[static_cast<size_t>(ref.list)];
				const auto& batch = data.batchMirror[data.groups[ref.group].firstBatch + ref.batch];
				if (data.instanceMirror[batch.firstInstance + ref.slot].boneOffset != renderSystem->boneRange(entity).offset) {
					pending.push_back(entity);
				}
			}
		}

		// OutlineComponent is added and removed straight on the registry, with no event, so the outlined set is
		// compared every frame (a handful of entities) and whoever joined or left it is read again.
		std::vector<ecss::EntityId> outlined;
		for (auto [entity, outline] : ECSHandler::registry().view<const OutlineComponent>()) {
			outlined.push_back(entity);
		}
		std::sort(outlined.begin(), outlined.end());
		if (outlined != mOutlined) {
			std::set_symmetric_difference(outlined.begin(), outlined.end(), mOutlined.begin(), mOutlined.end(), std::back_inserter(pending));
			mOutlined = std::move(outlined);
		}
		// Where the entities whose boxes moved stand now (markBounds); a placed copy's own place says where it stands, and an
		// entity not drawn has no spot to move.
		std::sort(bounds.begin(), bounds.end());
		bounds.erase(std::unique(bounds.begin(), bounds.end()), bounds.end());
		for (const auto entity : bounds) {
			if (mEntityRefs.contains(entity) && !mPlaced.contains(entity)) {
				spotEntity(entity);
			}
		}
		// So too the copies near the camera (nearFadeEntities, a handful): whoever came near or went is read again, into
		// its groups with the near fade or without.
		if (auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
			SFE_PROFILE_ZONE("Scene near fade");
			const auto& data = renderSystem->getRenderData();
			auto near = nearFadeEntities(data.mCameraPos, data.cameraProjection.getNear());
			if (near != mNearFade) {
				std::set_symmetric_difference(near.begin(), near.end(), mNearFade.begin(), mNearFade.end(), std::back_inserter(pending));
				mNearFade = std::move(near);
			}
		}

		mAdded.clear();
		mMoved.clear();
		bool rebuilt = mDirty.exchange(false, std::memory_order_acq_rel);
		// The copies placed, taken away, moved or reshaped since (place): before the entities, so an id given back and
		// taken again by an entity in between is read again as that entity below.
		{
			SFE_PROFILE_ZONE("Scene placed copies");
			applyPlacedChanges(materials);
		}
		if (!rebuilt) {
			SFE_PROFILE_ZONE("Scene entities");
			std::sort(pending.begin(), pending.end());
			pending.erase(std::unique(pending.begin(), pending.end()), pending.end());
			// Remove, then read again: a destroyed entity has nothing left to add, and a reused id adds its new self.
			for (const auto entity : pending) {
				removeEntity(entity);
				addEntity(entity, materials);
				if (mEntityRefs.contains(entity)) {
					mAdded.push_back(entity);
				}
			}
			// Moves leave slots behind; once those outnumber the live ones the list is packed again. Spare room
			// inside a batch or group is not left behind, or compact's own spare would trigger it every frame.
			for (auto& data : mLists) {
				const size_t leftInstances = data.instanceMirror.size() - data.ownedInstances;
				const size_t leftBatches = data.batchMirror.size() - data.ownedBatches;
				if (leftInstances > (std::max)(size_t{ 4096 }, static_cast<size_t>(data.liveInstances))
					|| leftBatches > (std::max)(size_t{ 1024 }, data.ownedBatches)) {
					compact(data);
				}
			}
		}
		if (rebuilt) {
			rebuildAll(materials);
			mAdded.clear();
			for (const auto& [entity, refs] : mEntityRefs) {
				mAdded.push_back(entity);
			}
			// And every copy placed, those in the tree too, which hold no instances: each one's transform goes up again.
			mPlaced.each([&](const ecss::EntityId id, const Placed&) { mAdded.push_back(id); });
		}
		// The placed copies came first: sorted, as RenderSystem stages them by runs of ids.
		std::sort(mAdded.begin(), mAdded.end());
		mAdded.erase(std::unique(mAdded.begin(), mAdded.end()), mAdded.end());
		// The tree: its bins where the lists lay them now, and what its views told of.
		sendBins();
		mCopies->update();
		// Each batch's draws go nearest the player's camera first, ordered by the cull itself (gpu_cull.cs) in every frame.
	}

	void GpuScene::upload() {
		// The cluster pass's tables before the lists' changes are sent and forgotten.
		for (const List list : { List::GBuffer, List::Shadow }) {
			auto& data = mLists[static_cast<size_t>(list)];
			if (data.layout != data.clusterLayoutSent || !data.batchDirty.ranges.empty()) {
				sendClusterTables(data, list);
			}
		}
		uploadList(mLists[static_cast<size_t>(List::GBuffer)], "GpuScene gbuffer");
		uploadList(mLists[static_cast<size_t>(List::Shadow)], "GpuScene shadow");
		uploadList(mLists[static_cast<size_t>(List::Transparent)], "GpuScene transparent");
		uploadList(mLists[static_cast<size_t>(List::Outline)], "GpuScene outline");

		// After the lists: every mesh an instance refers to already exists by then. The streamed meshes' levels changed first
		// (MeshStreaming), their entries with the rest.
		MeshStreaming::frame(frameSlots());
		mMeshes = MeshVaoRegistry::instance()->sendTable();
		uploadReach();
		mCopies->upload();
	}

	void GpuScene::stepBudget(const float ms) {
		const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		const float seconds = mBudgetAt < 0.0 ? 0.f : static_cast<float>(now - mBudgetAt);
		mBudgetAt = now;
		mBudget.step(ms, seconds, { .budgetMs = kBudgetMs, .most = kBudgetMost, .deadZone = kBudgetDeadZone, .rate = kBudgetRate });
	}

	void GpuScene::markEntity(const ecss::EntityId entity) {
		std::lock_guard lock(mPendingMutex);
		mPending.push_back(entity);
	}

	void GpuScene::markBones(const ecss::EntityId entity) {
		std::lock_guard lock(mPendingMutex);
		mPendingBones.push_back(entity);
	}

	void GpuScene::markBounds(const ecss::EntityId entity) {
		std::lock_guard lock(mPendingMutex);
		mPendingBounds.push_back(entity);
	}

	void GpuScene::rebuildAll(GpuMaterialTable& materials) {
		// Every instance acquires its material again below, and every shape its own; the holds they had are given back
		// after, each once, as the instances and shapes going would give them back. Not the table wiped: what draws by
		// itself holds its entries too (a pass with materials of its own), and a wiped table handed the indices it held to
		// whatever material came next, which it then drew with. Given back only after the new holds are taken, every
		// material keeps its index and its textures stay held throughout.
		std::vector<uint32_t> held;
		for (const auto& [entity, refs] : mEntityRefs) {
			for (const auto& ref : refs) {
				const auto& data = mLists[static_cast<size_t>(ref.list)];
				held.push_back(data.instanceMirror[data.batchMirror[data.groups[ref.group].firstBatch + ref.batch].firstInstance + ref.slot].material);
			}
		}
		for (auto& shape : mShapes) {
			for (const auto& resolved : shape.resolved) {
				held.push_back(resolved.material);
			}
			shape.resolved.clear();
			shape.binned = false;
		}
		// The tree's bins were the groups' batches: its shapes are told of their new ones as their copies are added below.
		mCopies->clearShapes();
		for (auto& data : mLists) {
			data.bins.clear();
			data.binByKey.clear();
			++data.layout;
			data.groups.clear();
			data.groupStates.clear();
			data.groupByKey.clear();
			data.instanceMirror.clear();
			data.batchMirror.clear();
			data.batchStates.clear();
			data.liveInstances = 0;
			data.ownedInstances = 0;
			data.ownedBatches = 0;
			// The mirrors are uploaded whole, into the buffers they already have when those are large enough.
			data.instanceDirty.all();
			data.batchDirty.all();
		}
		mEntityRefs.clear();
		// The entities' spots with their instances: each found again as it is added.
		for (const auto& [id, spot] : std::exchange(mSpots, {})) {
			moveSpot(id, &spot, nullptr);
		}
		for (auto [entity, transform, meshComp] : ECSHandler::registry().view<const ComponentsModule::TransformMatComp, const MeshComponent>()) {
			if (transform && meshComp) {
				addEntity(entity, materials);
			}
		}
		// Each copy where it goes now: in the tree or in the lists.
		mPlaced.each([&](const ecss::EntityId id, Placed& placed) {
			if (const bool want = treeWanted(placed, materials); want != placed.inTree) {
				placed.inTree = want;
				mTreeTouched.push_back(id);
			}
			addPlaced(id, placed, materials);
		});
		flushTree();
		// Adding one at a time grew every batch by doubling; lay them out again at the size they ended up.
		for (auto& data : mLists) {
			compact(data);
		}
		for (const auto index : held) {
			materials.release(index, true);
		}
	}

	size_t GpuScene::batchesOfMesh(const List list, const uint32_t mesh) const {
		const auto& data = mLists[static_cast<size_t>(list)];
		size_t count = 0;
		for (const auto& group : data.groups) {
			for (uint32_t i = 0; i < group.batchCount; ++i) {
				const auto& batch = data.batchMirror[group.firstBatch + i];
				count += batch.mesh == mesh && batch.instanceCount > 0;
			}
		}
		return count;
	}

	std::vector<uint32_t> GpuScene::groupsOf(const List list, const ecss::EntityId entity) const {
		std::vector<uint32_t> groups;
		if (const auto it = mEntityRefs.find(entity); it != mEntityRefs.end()) {
			for (const auto& ref : it->second) {
				if (ref.list == list && std::find(groups.begin(), groups.end(), ref.group) == groups.end()) {
					groups.push_back(ref.group);
				}
			}
		}
		return groups;
	}

	uint32_t GpuScene::largestBatch(const List list) const {
		const auto& data = mLists[static_cast<size_t>(list)];
		uint32_t largest = 0;
		for (const auto& batch : data.batchMirror) {
			largest = (std::max)(largest, batch.instanceCount);
		}
		return largest;
	}

	bool GpuScene::validate() const {
		for (const auto& [entity, refs] : mEntityRefs) {
			for (const auto& ref : refs) {
				const auto& data = mLists[static_cast<size_t>(ref.list)];
				if (ref.group >= data.groups.size() || ref.batch >= data.groups[ref.group].batchCount) {
					return false;
				}
				const uint32_t global = data.groups[ref.group].firstBatch + ref.batch;
				if (global >= data.batchMirror.size() || ref.slot >= data.batchMirror[global].instanceCount) {
					return false;
				}
				const auto& batch = data.batchMirror[global];
				if (batch.firstInstance + ref.slot >= data.instanceMirror.size()
					|| data.instanceMirror[batch.firstInstance + ref.slot].entity != entity
					|| data.batchStates[global].owners[ref.slot].entity != entity) {
					return false;
				}
			}
		}
		for (const auto& data : mLists) {
			size_t live = 0;
			size_t ownedInstances = 0;
			for (size_t b = 0; b < data.batchMirror.size(); ++b) {
				if (data.batchStates[b].owners.size() != data.batchMirror[b].instanceCount
					|| data.batchMirror[b].instanceCount > data.batchStates[b].capacity) {
					return false;
				}
				live += data.batchMirror[b].instanceCount;
				ownedInstances += data.batchStates[b].capacity;
			}
			size_t ownedBatches = 0;
			for (const auto& state : data.groupStates) {
				ownedBatches += state.batchCapacity;
			}
			const auto sameRecords = [](const auto& a, const auto& b) {
				return a.size() == b.size() && std::memcmp(a.data(), b.data(), a.size() * sizeof(a[0])) == 0;
			};
			if (mTrackUploads && (!sameRecords(data.instanceMirror, data.uploadedInstances) || !sameRecords(data.batchMirror, data.uploadedBatches))) {
				return false;
			}
			if (live != data.liveInstances || ownedInstances != data.ownedInstances || ownedBatches != data.ownedBatches
				|| data.ownedInstances > data.instanceMirror.size() || data.ownedBatches > data.batchMirror.size()) {
				return false;
			}
		}
		// Every copy with a box in each square it covers and in no other, or among the wide ones.
		size_t listed = 0;
		size_t wide = 0;
		bool lost = false;
		const auto stands = [&](const ecss::EntityId id, const Spot& spot) {
			const auto squares = squaresOf(spot);
			if (squares.wide) {
				++wide;
				lost = lost || std::count(mWide.begin(), mWide.end(), id) != 1;
			}
			for (int z = squares.z0; z <= squares.z1; ++z) {
				for (int x = squares.x0; x <= squares.x1; ++x) {
					++listed;
					const auto square = mSquares.find(squareKey(x, z));
					lost = lost || square == mSquares.end() || std::count(square->second.begin(), square->second.end(), id) != 1;
				}
			}
		};
		mPlaced.each([&](const ecss::EntityId id, const Placed& placed) {
			lost = lost || mSpots.contains(id);
			stands(id, spotOf(placed));
		});
		for (const auto& [id, spot] : mSpots) {
			stands(id, spot);
		}
		for (const auto& [key, ids] : mSquares) {
			listed -= ids.size();
		}
		return !lost && listed == 0 && wide == mWide.size();
	}

	void GpuScene::compact(ListData& data) {
		++mCompactions;
		++data.layout;
		// Groups back to back and their batches with them, each with a quarter spare. References hold a group,
		// a batch inside it and a slot inside that, so none of them moves.
		std::vector<SfeSceneInstance> packed;
		std::vector<SfeBatch> batches;
		std::vector<BatchState> states;
		packed.reserve(data.liveInstances + data.liveInstances / 4 + data.batchMirror.size() * 4);
		data.ownedInstances = 0;
		data.ownedBatches = 0;
		for (size_t g = 0; g < data.groups.size(); ++g) {
			auto& draw = data.groups[g];
			const auto first = static_cast<uint32_t>(batches.size());
			const uint32_t batchCapacity = draw.batchCount + draw.batchCount / 4 + 4;
			batches.resize(first + batchCapacity);
			states.resize(first + batchCapacity);
			for (uint32_t i = 0; i < draw.batchCount; ++i) {
				auto batch = data.batchMirror[draw.firstBatch + i];
				auto& state = data.batchStates[draw.firstBatch + i];
				const auto start = static_cast<uint32_t>(packed.size());
				packed.insert(packed.end(), data.instanceMirror.begin() + batch.firstInstance, data.instanceMirror.begin() + batch.firstInstance + batch.instanceCount);
				// A bin of the tree holds none: the walk puts its copies in the view's region; nor a clustered group's
				// own draw, whose clusters the cluster pass puts in its region.
				state.capacity = batch.kind == batchWord(BatchKind::TreeBin) || batch.kind == batchWord(BatchKind::ClusterDraw) ? 0u
					: batch.instanceCount + batch.instanceCount / 4 + 4;
				packed.resize(start + state.capacity);
				batch.firstInstance = start;
				data.ownedInstances += state.capacity;
				batches[first + i] = batch;
				states[first + i] = std::move(state);
			}
			draw.firstBatch = first;
			data.groupStates[g].batchCapacity = batchCapacity;
			data.ownedBatches += batchCapacity;
		}
		data.instanceMirror = std::move(packed);
		data.batchMirror = std::move(batches);
		data.batchStates = std::move(states);
		data.instanceDirty.all();
		data.batchDirty.all();
	}

	const RenderMeshData& GpuScene::casterOf(const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material) const {
		// Glass casts through the glass proxy when there is one; a transparent surface of a shader of its own, its own shape.
		const auto transparentShader = material.transparent ? MaterialRules::transparentShader(material) : std::string{};
		return transparentShader == ComponentsModule::DefaultGlassFS && mGlassShadowProxy ? mGlassShadowProxy : mesh;
	}

	uint32_t GpuScene::shadowGroupOf(const RenderMeshData& caster, const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material) {
		if (caster.indexCount == 0 || !material.castsShadow) {
			return UINT32_MAX;
		}
		const bool dithered = material.opacity > 0.f && material.opacity < 0.999f;
		const float cutoff = MaterialRules::cutoutCutoff(material.alphaCutoff, material.alphaFromMaps, material.fragmentShader);
		const bool cutout = material.alphaFromMaps || cutoff > 0.f || dithered;
		DrawGroup group;
		group.maskTexture = !cutout ? TextureHandle{}
			: material.alphaFromMaps ? MaterialRules::maskTexture(material.materials) : MaterialRules::diffuseTexture(material.materials);
		group.cutout = cutout;
		group.transparent = material.transparent;
		group.skinned = caster.skinned;
		group.clustered = clusteredGroup(List::Shadow, caster, material);
		// A displaced relief casts the shadow of its relief, cut and moved as the surface is: the one map its heights
		// are read from goes with it.
		group.tessellated = material.tessellated() && &caster == &mesh;
		if (group.tessellated) {
			for (uint8_t i = 0; i < material.materials.materialsCount; ++i) {
				if (material.materials.material[i].slot == SFE::HEIGHT) {
					group.reliefTexture = material.materials.material[i].device();
				}
			}
		}
		const auto key = std::to_string(group.maskTexture.id) + (cutout ? "|c" : "|o") + (material.transparent ? "t" : "s")
			+ (group.tessellated ? "|tess" + std::to_string(group.reliefTexture.id) : "") + (group.skinned ? "|skin" : "")
			+ (group.clustered ? "|clus" : "");
		return groupFor(List::Shadow, key, std::move(group));
	}

	uint32_t GpuScene::transparentGroupOf(const ComponentsModule::MaterialComponent& material) {
		// A group and one batch a pair of shaders whatever the mesh, and another for it solid: sortTransparent orders each
		// one's instances by depth. The vertex shader the material's own (TransparentPass::pipelineFor).
		const auto transparentShader = MaterialRules::transparentShader(material);
		DrawGroup group;
		group.vertexShader = material.vertexShader.empty() ? std::string(ComponentsModule::DefaultGBufferVS) : material.vertexShader;
		group.fragmentShader = transparentShader;
		group.solid = material.solidGlass;
		// Sorted together whatever their meshes, so drawn by the skin's variant, which draws the rigid ones as well:
		// glass is little of a scene.
		group.skinned = true;
		const auto key = group.vertexShader + '|' + transparentShader;
		const auto index = groupFor(List::Transparent, material.solidGlass ? key + "|solid" : key, std::move(group));
		if (material.thick() && transparentShader == ComponentsModule::DefaultGlassFS) {
			mLists[static_cast<size_t>(List::Transparent)].groups[index].bends = true;
		}
		return index;
	}

	uint32_t GpuScene::gbufferGroupOf(const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material, const bool worded,
		const bool nearFade) {
		DrawGroup group;
		group.vertexShader = material.vertexShader.empty() ? std::string(ComponentsModule::DefaultGBufferVS) : material.vertexShader;
		group.fragmentShader = material.fragmentShader.empty() ? std::string(ComponentsModule::DefaultGBufferFS) : material.fragmentShader;
		// Whether the G-buffer shader discards: GpuMaterialTable gives it a cutoff exactly then.
		group.cutout = material.alphaDither || MaterialRules::cutoutCutoff(material.alphaCutoff, material.alphaFromMaps, material.fragmentShader) > 0.f;
		group.drawClass = MaterialRules::drawClass(material);
		// A relief that writes its depth where the eye's ray met it (SFE::Relief::depthOffset) has shaders of its own, as
		// the depth written costs the early test the rest keep.
		const bool reliefDepth = material.relief.depth > 0.f && material.relief.parallax && material.relief.depthOffset;
		if (!group.cutout && group.fragmentShader == ComponentsModule::DefaultGBufferFS) {
			group.fragmentShader = reliefDepth ? ComponentsModule::DefaultGBufferReliefSolidFS : ComponentsModule::DefaultGBufferSolidFS;
		}
		else if (reliefDepth && group.fragmentShader == ComponentsModule::DefaultGBufferFS) {
			group.fragmentShader = ComponentsModule::DefaultGBufferReliefFS;
		}
		group.textures = material.materials;
		group.textureKey = MaterialRules::textureKey(material.materials);
		group.oneSided = mesh.oneSided;
		group.skinned = mesh.skinned;
		// A vertex shader of the material's own may hand on words of its own making (an application's instanced
		// pieces); the engine's hands on the entity's.
		group.worded = worded || group.vertexShader != ComponentsModule::DefaultGBufferVS;
		group.nearFade = nearFade;
		group.tessellated = material.tessellated();
		// Furred: its shells drawn after it, as many for the whole group (GeometryPass).
		group.furShells = material.furred() ? static_cast<uint32_t>(std::clamp(material.fur.shells, 1.f, 64.f)) : 0u;
		group.clustered = clusteredGroup(List::GBuffer, mesh, material);
		const auto key = group.vertexShader + '|' + group.fragmentShader + '|' + std::to_string(group.textureKey)
			+ (group.oneSided ? "|one" : "|two") + (group.drawClass == ComponentsModule::DrawClass::Ground ? "|ground" : "")
			+ (group.tessellated ? "|tess" : "") + (group.furShells ? "|fur" + std::to_string(group.furShells) : "")
			+ (group.skinned ? "|skin" : "") + (group.worded ? "|words" : "") + (group.nearFade ? "|near" : "")
			+ (group.clustered ? "|clus" : "");
		return groupFor(List::GBuffer, key, std::move(group));
	}

	void GpuScene::addEntity(const ecss::EntityId entity, GpuMaterialTable& materials) {
		// A copy placed without an entity (place): its shape's instances.
		if (const auto* placed = mPlaced.find(entity)) {
			addPlaced(entity, *placed, materials);
			return;
		}
		static const ComponentsModule::MaterialComponent kNoMaterial;
		auto& registry = ECSHandler::registry();
		const auto meshComp = registry.pinComponent<const MeshComponent>(entity);
		if (!meshComp || !registry.hasComponent<ComponentsModule::TransformMatComp>(entity)) {
			return;
		}
		const auto matComp = registry.pinComponent<const MaterialComponent>(entity);
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const uint32_t boneOffset = renderSystem ? renderSystem->boneRange(entity).offset : 0;
		// Its words (EntityUser), for the G-buffer's shaders: the scene reads it again when they come or go
		// (RenderSystem, EntityUser::takeKindChanges).
		const bool hasWords = EntityUser::instance().get(entity)[EntityUser::kKind] != 0;
		// Where it stands, for the near fade; near the camera, or with no box yet to tell whether it is: its G-buffer groups
		// keep the near fade.
		spotEntity(entity);
		const bool boxed = mSpots.contains(entity);
		const bool nearFade = !boxed || std::binary_search(mNearFade.begin(), mNearFade.end(), entity);
		auto& refs = mEntityRefs[entity];

		meshComp->forEachDrawMesh(matComp.get(), [&](const RenderMeshData& mesh, const MaterialComponent* mat) {
			const auto& material = mat ? *mat : kNoMaterial;
			// One reference per instance, released when that instance is removed.
			const auto materialIndex = [&] { return materials.acquire(material, true); };

			const auto& caster = casterOf(mesh, material);
			if (const auto shadow = shadowGroupOf(caster, mesh, material); shadow != UINT32_MAX) {
				const uint32_t levels = levelsIn(mLists[static_cast<size_t>(List::Shadow)].groups[shadow], caster);
				for (uint32_t level = 0; level < levels; ++level) {
					const uint32_t levelMesh = caster.meshId + level;
					addInstance(refs, entity, List::Shadow, shadow, levelMesh, { entity, levelMesh, materialIndex(), boneOffset });
				}
			}

			if (mesh.indexCount == 0 || material.shadowOnly) {
				return;
			}
			if (mat && mat->transparent) {
				addInstance(refs, entity, List::Transparent, transparentGroupOf(material), 0, { entity, mesh.meshId, materialIndex(), boneOffset });
				return;
			}
			const auto index = gbufferGroupOf(mesh, material, hasWords, nearFade);
			// Once under every level of the chain. The levels are consecutive mesh ids, they share the draw
			// group, and the culling keeps the one whose level matches the size on screen, so this costs a
			// slot per level and a draw whose instance count is zero for the levels not in use. A clustered group's under
			// the first alone: its clusters are its levels.
			const uint32_t levels = levelsIn(mLists[static_cast<size_t>(List::GBuffer)].groups[index], mesh);
			for (uint32_t level = 0; level < levels; ++level) {
				const uint32_t levelMesh = mesh.meshId + level;
				addInstance(refs, entity, List::GBuffer, index, levelMesh, { entity, levelMesh, materialIndex(), boneOffset });
			}
		});

		// Outlined entities draw every submesh again into the outline list, with no material of their own: under every
		// level of its chain, as the G-buffer's, since the cull draws an instance only from the batch of the level its size
		// on screen asks for.
		if (registry.hasComponent<OutlineComponent>(entity)) {
			// The skin's variant (g_buffer_outlines.vs as it is): what is outlined is a few things.
			const auto group = groupFor(List::Outline, "outline", DrawGroup{ .skinned = true });
			for (const auto& node : meshComp->meshGraph) {
				if (node.value && node.value.indexCount != 0) {
					for (uint32_t level = 0; level < (std::max)(1u, node.value.lodCount); ++level) {
						const uint32_t levelMesh = node.value.meshId + level;
						addInstance(refs, entity, List::Outline, group, levelMesh, { entity, levelMesh, materials.acquire(kNoMaterial, true), boneOffset });
					}
				}
			}
		}

		if (refs.empty()) {
			mEntityRefs.erase(entity);
			return;
		}
		mMaxEntity = (std::max)(mMaxEntity, entity);
	}

	uint32_t GpuScene::addShape(std::vector<ShapePart> parts, const Math::Vec3& boundsMin, const Math::Vec3& boundsMax,
		std::shared_ptr<const VoxelModel> voxels) {
		Shape shape;
		// Drawn as an entity's would be: a hidden part not at all; one hung from bones only by a copy posed by bones of its
		// own (posePlaced), with no voxels. Its voxels number the parts as they were given.
		for (auto& part : parts) {
			if (part.material.hidden || !part.mesh) {
				shape.voxelParts.push_back(UINT32_MAX);
				continue;
			}
			if (part.mesh.skinned) {
				shape.voxelParts.push_back(UINT32_MAX);
				if (const auto entry = MeshVaoRegistry::instance()->meshEntry(part.mesh.meshId); entry.skinned >= 2u) {
					shape.poseBounds = (std::max)(shape.poseBounds, entry.skinned - 1u);
				}
			}
			else {
				shape.voxelParts.push_back(static_cast<uint32_t>(shape.parts.size()));
			}
			shape.parts.push_back(std::move(part));
		}
		shape.voxels = voxels && *voxels ? std::move(voxels) : nullptr;
		shape.boundsMin = boundsMin;
		shape.boundsMax = boundsMax;
		mShapes.push_back(std::move(shape));
		return static_cast<uint32_t>(mShapes.size() - 1);
	}

	ecss::EntityId GpuScene::place(const uint32_t shape, const Math::Mat4& transform, const float reach) {
		// An id a copy gave back is taken again: it holds nothing in the registry, and destroying it would send the
		// entities' events for nothing. What the GPU drew it with before goes up ahead of the new, in the queue's order.
		ecss::EntityId id = ecss::INVALID_ID;
		{
			std::lock_guard lock(mFreedMutex);
			if (!mFreed.empty()) {
				id = mFreed.back();
				mFreed.pop_back();
			}
		}
		if (id == ecss::INVALID_ID) {
			id = ECSHandler::registry().takeEntity();
		}
		mPlacedChanges.push_back({ PlacedChange::Kind::Place, id, shape, reach, Math::Affine::of(transform) });
		return id;
	}

	void GpuScene::unplace(const ecss::EntityId id) {
		mPlacedChanges.push_back({ PlacedChange::Kind::Unplace, id });
	}

	void GpuScene::movePlaced(const ecss::EntityId id, const Math::Mat4& transform) {
		mPlacedChanges.push_back({ PlacedChange::Kind::Move, id, 0, 0.f, Math::Affine::of(transform) });
	}

	void GpuScene::posePlaced(const ecss::EntityId id, std::vector<Math::Mat4> bones) {
		PlacedChange change{ PlacedChange::Kind::Pose, id };
		change.bones = std::move(bones);
		mPlacedChanges.push_back(std::move(change));
	}

	const std::vector<Math::Mat4>* GpuScene::placedPose(const ecss::EntityId id) const {
		const auto it = mPoses.find(id);
		return it == mPoses.end() ? nullptr : &it->second;
	}

	uint32_t GpuScene::placedPoseBounds(const ecss::EntityId id) const {
		const auto* placed = mPlaced.find(id);
		return !placed || placed->shape >= mShapes.size() ? 0u : mShapes[placed->shape].poseBounds;
	}

	void GpuScene::reshapePlaced(const ecss::EntityId id, const uint32_t shape) {
		mPlacedChanges.push_back({ PlacedChange::Kind::Reshape, id, shape });
	}

	void GpuScene::setPlacedReach(const ecss::EntityId id, const float reach) {
		mPlacedChanges.push_back({ PlacedChange::Kind::Reach, id, 0, reach });
	}

	std::optional<Math::Mat4> GpuScene::placedTransform(const ecss::EntityId id) const {
		const auto* placed = mPlaced.find(id);
		return placed ? std::optional{ placed->place.matrix() } : std::nullopt;
	}

	std::vector<ecss::EntityId> GpuScene::placedIds() const {
		std::vector<ecss::EntityId> ids;
		ids.reserve(mPlaced.size());
		mPlaced.each([&](const ecss::EntityId id, const Placed&) { ids.push_back(id); });
		return ids;
	}

	GpuScene::Spot GpuScene::spotOf(const Placed& placed) const {
		const auto& shape = mShapes[placed.shape];
		const Math::Vec3 centre = (shape.boundsMin + shape.boundsMax) * 0.5f;
		const Math::Vec3 extents = (shape.boundsMax - shape.boundsMin) * 0.5f;
		const auto m = placed.place.matrix();
		const auto at = m * Math::Vec4(centre, 1.f);
		Math::Vec3 half;
		for (int i = 0; i < 3; ++i) {
			half[i] = std::abs(m[0][i]) * extents.x + std::abs(m[1][i]) * extents.y + std::abs(m[2][i]) * extents.z;
		}
		return { { at.x, at.y, at.z }, half };
	}

	void GpuScene::resolveShape(Shape& shape, GpuMaterialTable& materials) {
		shape.resolved.assign(shape.parts.size(), {});
		shape.glass = false;
		shape.kinds = 0;
		shape.binned = false;
		for (size_t i = 0; i < shape.parts.size(); ++i) {
			const auto& part = shape.parts[i];
			auto& resolved = shape.resolved[i];
			// The shape's own hold: an index its copies hold again, kept until the scene is built again (rebuildAll gives
			// it back once the shape has taken it again).
			resolved.material = materials.acquire(part.material, true);
			resolved.shadow = shadowGroupOf(casterOf(part.mesh, part.material), part.mesh, part.material);
			if (resolved.shadow != UINT32_MAX) {
				shape.kinds |= 1u << static_cast<uint32_t>(List::Shadow);
			}
			if (part.mesh.indexCount == 0 || part.material.shadowOnly) {
				continue;
			}
			if (part.material.transparent) {
				resolved.glass = transparentGroupOf(part.material);
				shape.glass = true;
				continue;
			}
			resolved.gbuffer[0] = gbufferGroupOf(part.mesh, part.material, false, false);
			resolved.gbuffer[1] = gbufferGroupOf(part.mesh, part.material, false, true);
			if (shape.worded) {
				resolved.gbuffer[2] = gbufferGroupOf(part.mesh, part.material, true, false);
				resolved.gbuffer[3] = gbufferGroupOf(part.mesh, part.material, true, true);
			}
			shape.kinds |= 1u << static_cast<uint32_t>(List::GBuffer);
		}
	}

	void GpuScene::addPlaced(const ecss::EntityId id, const Placed& placed, GpuMaterialTable& materials) {
		auto& shape = mShapes[placed.shape];
		if (shape.resolved.size() != shape.parts.size()) {
			resolveShape(shape, materials);
		}
		// Its words (EntityUser), read again when they come or go (RenderSystem, EntityUser::takeKindChanges): drawn by
		// the groups that read them, its shape's made the first time a copy of it has any (its bins made again with them).
		const bool worded = EntityUser::instance().get(id)[EntityUser::kKind] != 0;
		if (worded && !shape.worded) {
			shape.worded = true;
			for (size_t i = 0; i < shape.parts.size(); ++i) {
				auto& resolved = shape.resolved[i];
				if (resolved.gbuffer[0] != UINT32_MAX) {
					resolved.gbuffer[2] = gbufferGroupOf(shape.parts[i].mesh, shape.parts[i].material, true, false);
					resolved.gbuffer[3] = gbufferGroupOf(shape.parts[i].mesh, shape.parts[i].material, true, true);
				}
			}
			shape.binned = false;
		}
		// In the tree: no instances, its shape's bins; whether it reads words, the walk's to tell.
		if (placed.inTree) {
			binShape(placed.shape, materials);
			mCopies->setWorded(static_cast<uint32_t>(id), worded);
			mMaxEntity = (std::max)(mMaxEntity, id);
			return;
		}
		const bool nearFade = std::binary_search(mNearFade.begin(), mNearFade.end(), id);
		// Posed by bones of its own: its parts hung from bones drawn by them, from where its range in the bones' buffer is
		// (RenderSystem::boneRange, the room for its parts' pose boxes before it); without a pose, those parts left out.
		uint32_t boneOffset = 0;
		if (placed.posed) {
			if (auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
				boneOffset = renderSystem->boneRange(id).offset;
			}
		}
		auto& refs = mEntityRefs[id];
		for (size_t i = 0; i < shape.parts.size(); ++i) {
			const auto& mesh = shape.parts[i].mesh;
			if (mesh.skinned && !placed.posed) {
				continue;
			}
			const auto& resolved = shape.resolved[i];
			const auto add = [&](const List list, const uint32_t group, const uint32_t batchKey, const uint32_t levelMesh) {
				materials.hold(resolved.material, true);
				addInstance(refs, id, list, group, batchKey, { id, levelMesh, resolved.material, boneOffset });
			};
			if (resolved.shadow != UINT32_MAX) {
				const auto& caster = casterOf(mesh, shape.parts[i].material);
				const uint32_t levels = levelsIn(mLists[static_cast<size_t>(List::Shadow)].groups[resolved.shadow], caster);
				for (uint32_t level = 0; level < levels; ++level) {
					add(List::Shadow, resolved.shadow, caster.meshId + level, caster.meshId + level);
				}
			}
			if (resolved.glass != UINT32_MAX) {
				add(List::Transparent, resolved.glass, 0, mesh.meshId);
			}
			if (const auto group = resolved.gbuffer[(worded ? 2 : 0) + (nearFade ? 1 : 0)]; group != UINT32_MAX) {
				const uint32_t levels = levelsIn(mLists[static_cast<size_t>(List::GBuffer)].groups[group], mesh);
				for (uint32_t level = 0; level < levels; ++level) {
					add(List::GBuffer, group, mesh.meshId + level, mesh.meshId + level);
				}
			}
		}
		if (refs.empty()) {
			mEntityRefs.erase(id);
			return;
		}
		mMaxEntity = (std::max)(mMaxEntity, id);
	}

	void GpuScene::setReachOf(const ecss::EntityId id, const float reach) {
		if (static_cast<size_t>(id) >= mReach.size()) {
			if (reach == 0.f) {
				return;
			}
			mReach.resize(static_cast<size_t>(id) + 1 + static_cast<size_t>(id) / 4, 0.f);
			mReachDirty.all();
		}
		if (mReach[id] != reach) {
			mReach[id] = reach;
			mReachDirty.add(id, id + 1);
		}
	}

	void GpuScene::applyPlacedChanges(GpuMaterialTable& materials) {
		// Where a copy goes now, in the tree or the lists: its instances taken away and given again when that changes, or
		// when `again` (its parts drawn otherwise: posed, unposed, its bones' room taken anew).
		const auto rehome = [&](const ecss::EntityId id, Placed& placed, const bool again) {
			const bool want = treeWanted(placed, materials);
			if (want == placed.inTree && !again) {
				return;
			}
			if (want != placed.inTree) {
				mTreeTouched.push_back(id);
			}
			placed.inTree = want;
			removeEntity(id);
			addPlaced(id, placed, materials);
		};
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const double now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
		mPosed.clear();
		mUnposed.clear();
		auto changes = std::exchange(mPlacedChanges, {});
		for (auto& change : changes) {
			auto* const found = mPlaced.find(change.id);
			switch (change.kind) {
			case PlacedChange::Kind::Place: {
				// Of an entity that had the id before, or of the copy itself placed again: what was drawn of it goes.
				const auto was = found ? std::optional{ spotOf(*found) } : std::nullopt;
				removeEntity(change.id);
				auto& stored = mPlaced.take(change.id);
				stored = {};
				stored.place = change.place;
				stored.shape = change.shape;
				stored.reach = change.reach;
				stored.inTree = treeWanted(stored, materials);
				const auto stands = spotOf(stored);
				moveSpot(change.id, was ? &*was : nullptr, &stands);
				addPlaced(change.id, stored, materials);
				setReachOf(change.id, change.reach);
				mAdded.push_back(change.id);
				if (stored.inTree) {
					mTreeTouched.push_back(change.id);
				}
				break;
			}
			case PlacedChange::Kind::Unplace:
				if (found) {
					if (found->inTree) {
						mTreeTouched.push_back(change.id);
					}
					const auto was = spotOf(*found);
					moveSpot(change.id, &was, nullptr);
					mPlaced.erase(change.id);
					removeEntity(change.id);
					setReachOf(change.id, 0.f);
					mMoving.erase(change.id);
					// Its pose's room given back (RenderSystem, unposed), before its id is taken again.
					if (mPoses.erase(change.id) != 0) {
						std::erase(mPosed, change.id);
						mUnposed.push_back(change.id);
					}
					// Its words go with it, as an entity's do, before its id is taken again.
					EntityUser::instance().clear(change.id);
					mCopies->setWorded(static_cast<uint32_t>(change.id), false);
					std::lock_guard lock(mFreedMutex);
					mFreed.push_back(change.id);
				}
				break;
			case PlacedChange::Kind::Move:
				if (found) {
					const auto was = spotOf(*found);
					found->place = change.place;
					const auto stands = spotOf(*found);
					moveSpot(change.id, &was, &stands);
					mMoved.push_back(change.id);
					// The lists' while it moves: out of the tree at its first move, back once it has lain still (below).
					mMoving[change.id] = now;
					if (!found->moving) {
						found->moving = true;
						rehome(change.id, *found, false);
					}
					if (found->inTree) {
						mTreeTouched.push_back(change.id);
					}
				}
				break;
			case PlacedChange::Kind::Reshape:
				if (found && found->shape != change.shape) {
					const bool wasInTree = found->inTree;
					const auto was = spotOf(*found);
					found->shape = change.shape;
					const auto stands = spotOf(*found);
					moveSpot(change.id, &was, &stands);
					found->inTree = treeWanted(*found, materials);
					if (wasInTree || found->inTree) {
						mTreeTouched.push_back(change.id);
					}
					// Posed, its bones' room taken anew with the room its new shape's pose boxes want.
					if (found->posed && renderSystem) {
						renderSystem->forgetBones(change.id);
						mPosed.push_back(change.id);
					}
					removeEntity(change.id);
					addPlaced(change.id, *found, materials);
				}
				break;
			case PlacedChange::Kind::Reach:
				if (found) {
					found->reach = change.reach;
					setReachOf(change.id, change.reach);
					// Into the tree or out of it: its instances taken away or given.
					rehome(change.id, *found, false);
				}
				break;
			case PlacedChange::Kind::Pose:
				if (found) {
					const auto had = mPoses.find(change.id);
					const bool wasPosed = had != mPoses.end();
					const bool posed = !change.bones.empty();
					// Another count of bones: room for them taken anew, at an offset its instances are given again with.
					const bool resized = wasPosed && posed && had->second.size() != change.bones.size();
					if (resized && renderSystem) {
						renderSystem->forgetBones(change.id);
					}
					if (posed) {
						mPoses[change.id] = std::move(change.bones);
						std::erase(mUnposed, change.id);
						mPosed.push_back(change.id);
					}
					else if (wasPosed) {
						mPoses.erase(had);
						std::erase(mPosed, change.id);
						mUnposed.push_back(change.id);
					}
					found->posed = posed;
					rehome(change.id, *found, wasPosed != posed || resized);
				}
				break;
			}
		}
		// The copies that have lain still since they last moved: back where they go (the tree, for most).
		for (auto it = mMoving.begin(); it != mMoving.end();) {
			if (now - it->second < kStillSeconds) {
				++it;
				continue;
			}
			if (auto* placed = mPlaced.find(it->first)) {
				placed->moving = false;
				rehome(it->first, *placed, false);
			}
			it = mMoving.erase(it);
		}
		flushTree();
		// Placed and moved in one update: its transform goes up once, as a placed one's.
		for (auto* ids : { &mMoved, &mPosed, &mUnposed }) {
			std::sort(ids->begin(), ids->end());
			ids->erase(std::unique(ids->begin(), ids->end()), ids->end());
		}
	}

	bool GpuScene::treeWanted(const Placed& placed, GpuMaterialTable& materials) {
		if (!mTreeOn || placed.reach != 0.f || placed.moving || placed.posed || placed.shape >= mShapes.size()) {
			return false;
		}
		auto& shape = mShapes[placed.shape];
		if (shape.resolved.size() != shape.parts.size()) {
			resolveShape(shape, materials);
		}
		return !shape.glass && shape.kinds != 0;
	}

	uint32_t GpuScene::binChain(const List list, const uint32_t group, const uint32_t mesh, const uint32_t levels) {
		auto& data = mLists[static_cast<size_t>(list)];
		const uint64_t key = (uint64_t{ group } << 32) | mesh;
		if (const auto it = data.binByKey.find(key); it != data.binByKey.end()) {
			return it->second;
		}
		const auto first = static_cast<uint32_t>(data.bins.size());
		for (uint32_t level = 0; level < levels; ++level) {
			// A batch of the group of its own, which no instance joins (not in batchesByKey) and the flat cull leaves.
			if (data.groups[group].batchCount == data.groupStates[group].batchCapacity) {
				growGroup(data, group, data.groupStates[group].batchCapacity * 2);
			}
			const uint32_t local = data.groups[group].batchCount++;
			const uint32_t global = data.groups[group].firstBatch + local;
			data.batchMirror[global] = { static_cast<uint32_t>(data.instanceMirror.size()), 0, mesh + level, batchWord(BatchKind::TreeBin) };
			data.batchStates[global] = {};
			data.batchDirty.add(global, global + 1);
			data.bins.push_back({ group, local, mesh + level });
		}
		data.binByKey.emplace(key, first);
		++data.layout;
		return first;
	}

	void GpuScene::binShape(const uint32_t shapeIndex, GpuMaterialTable& materials) {
		auto& shape = mShapes[shapeIndex];
		if (shape.resolved.size() != shape.parts.size()) {
			resolveShape(shape, materials);
		}
		if (shape.binned) {
			return;
		}
		shape.binned = true;
		// By its voxels' numbering of the parts: one left out has no bins and the default material.
		std::vector<SfeTreePart> records(shape.voxelParts.size());
		for (size_t v = 0; v < shape.voxelParts.size(); ++v) {
			const uint32_t i = shape.voxelParts[v];
			if (i == UINT32_MAX) {
				continue;
			}
			const auto& mesh = shape.parts[i].mesh;
			const auto& resolved = shape.resolved[i];
			auto& record = records[v];
			record.material = resolved.material;
			record.mesh = mesh.meshId;
			record.lodCount = (std::max)(1u, mesh.lodCount);
			// Each group's chain of the mesh's levels; a clustered group's of its first alone, marked (SceneCopies::kClusteredBin).
			const auto chain = [&](const List list, const uint32_t group) {
				const auto& drawn = mLists[static_cast<size_t>(list)].groups[group];
				return binChain(list, group, mesh.meshId, levelsIn(drawn, mesh)) | (drawn.clustered ? SceneCopies::kClusteredBin : 0u);
			};
			if (resolved.gbuffer[0] != UINT32_MAX) {
				record.binPlain = chain(List::GBuffer, resolved.gbuffer[0]);
			}
			if (resolved.gbuffer[1] != UINT32_MAX) {
				record.binNear = chain(List::GBuffer, resolved.gbuffer[1]);
			}
			if (resolved.gbuffer[2] != UINT32_MAX) {
				record.binPlainWorded = chain(List::GBuffer, resolved.gbuffer[2]);
			}
			if (resolved.gbuffer[3] != UINT32_MAX) {
				record.binNearWorded = chain(List::GBuffer, resolved.gbuffer[3]);
			}
			// No glass in the tree: a part casts with its own mesh (casterOf).
			if (resolved.shadow != UINT32_MAX) {
				record.binShadow = chain(List::Shadow, resolved.shadow);
			}
		}
		// Its impostor of the parts the G-buffer draws, numbered as its voxels number them.
		SceneImpostors::Source impostor;
		impostor.lo = shape.boundsMin;
		impostor.hi = shape.boundsMax;
		for (size_t v = 0; v < shape.voxelParts.size(); ++v) {
			const uint32_t i = shape.voxelParts[v];
			if (i != UINT32_MAX && shape.resolved[i].gbuffer[0] != UINT32_MAX) {
				impostor.parts.push_back({ shape.parts[i].mesh, shape.parts[i].material, shape.resolved[i].material, static_cast<uint32_t>(v) });
			}
		}
		mCopies->setShape(shapeIndex, records, shape.voxels, std::move(impostor));
	}

	void GpuScene::flushTree() {
		if (mTreeTouched.empty()) {
			return;
		}
		std::sort(mTreeTouched.begin(), mTreeTouched.end());
		mTreeTouched.erase(std::unique(mTreeTouched.begin(), mTreeTouched.end()), mTreeTouched.end());
		std::vector<SceneCopies::Placement> placements;
		std::vector<uint32_t> removals;
		for (const auto id : mTreeTouched) {
			if (const auto* placed = mPlaced.find(id); placed && placed->inTree) {
				SceneCopies::Placement placement;
				placement.object = static_cast<uint32_t>(id);
				placement.shape = placed->shape;
				const auto spot = spotOf(*placed);
				placement.lo = spot.centre - spot.half;
				placement.hi = spot.centre + spot.half;
				placement.kinds = mShapes[placed->shape].kinds;
				placements.push_back(placement);
			}
			else if (mCopies->contains(static_cast<uint32_t>(id))) {
				removals.push_back(static_cast<uint32_t>(id));
			}
		}
		mTreeTouched.clear();
		mCopies->remove(removals);
		mCopies->place(placements);
	}

	void GpuScene::sendBins() {
		for (const List list : { List::GBuffer, List::Shadow }) {
			auto& data = mLists[static_cast<size_t>(list)];
			if (data.layout == data.layoutSent) {
				continue;
			}
			data.layoutSent = data.layout;
			std::vector<SfeTreeBin> bins;
			bins.reserve(data.bins.size());
			for (const auto& bin : data.bins) {
				bins.push_back({ data.groups[bin.group].firstBatch + bin.local, bin.mesh });
			}
			mCopies->setBins(static_cast<uint32_t>(list), std::move(bins));
		}
	}

	void GpuScene::uploadReach() {
		auto* rhi = Engine::instance()->rhi();
		const size_t needed = (std::max)(mReach.size(), size_t{ 4 });
		if (!mReachBuffer || mReachCapacity < needed) {
			retire(mReachBuffer);
			mReachCapacity = needed + needed / 2;
			const std::vector<float> zeros(mReachCapacity, 0.f);
			mReachBuffer = createBuffer(mReachCapacity * sizeof(float), BufferUsage::Storage, CpuAccess::None, zeros.data(), "GpuScene reach", kSceneFrom);
			mReachDirty.all();
		}
		for (const auto& [lo, hi] : mReachDirty.ranges) {
			const size_t end = (std::min)(static_cast<size_t>(hi), mReach.size());
			if (lo < end) {
				rhi->updateBuffer(mReachBuffer, lo * sizeof(float), (end - lo) * sizeof(float), mReach.data() + lo);
			}
		}
		mReachDirty.ranges.clear();
	}

	void GpuScene::removeEntity(const ecss::EntityId entity) {
		// An entity's spot goes with its instances; a placed copy's is its place's (applyPlacedChanges).
		dropSpot(entity);
		const auto it = mEntityRefs.find(entity);
		if (it == mEntityRefs.end()) {
			return;
		}
		// Each removal can move another slot into the hole and rewrites that slot's reference, this entity's own
		// included, so every reference is read at the moment it is removed.
		auto& refs = it->second;
		for (size_t i = 0; i < refs.size(); ++i) {
			removeInstance(refs[i]);
		}
		mEntityRefs.erase(it);
	}

	namespace {
		// A variant of a variant (ShaderBase::loadShaderCode): one more define after the ones it names.
		std::string withDefine(const std::string& shader, const std::string_view define) {
			return shader + (shader.find('?') == std::string::npos ? '?' : '&') + std::string(define);
		}
	}

	std::string GpuScene::vertexVariant(const std::string& shader, const bool skinned) {
		return skinned ? shader : withDefine(shader, "SFE_RIGID");
	}

	std::string GpuScene::vertexVariant(const std::string& shader, const VertexKind kind) {
		const bool skinned = kind == VertexKind::Skinned || kind == VertexKind::ClusteredSkinned;
		return pulled(kind) ? withDefine(vertexVariant(shader, skinned), "SFE_CLUSTERED") : vertexVariant(shader, skinned);
	}

	VertexLayoutDesc GpuScene::vertexLayout(const VertexKind kind) {
		return pulled(kind) ? VertexLayoutDesc{} : VertexStreams::layout();
	}

	void GpuScene::bindGeometry(const CommandListHandle cmd, const View& view, const DrawGroup& group) const {
		auto* rhi = Engine::instance()->rhi();
		auto* meshes = MeshVaoRegistry::instance();
		if (group.clustered) {
			// Before the view's first cull it has none: the shared ones, which its command (none drawn) never reads.
			const auto indices = SceneClusters::indices(view.clusters.get());
			rhi->cmdBindIndexBuffer(cmd, indices ? indices : meshes->indexBuffer(), IndexType::Uint32, 0);
			return;
		}
		meshes->bindVertexBuffers(cmd);
		rhi->cmdBindIndexBuffer(cmd, meshes->indexBuffer(), IndexType::Uint32, 0);
	}

	bool GpuScene::clusteredGroup(const List list, const RenderMeshData& mesh, const ComponentsModule::MaterialComponent& material) const {
		if (!mClustersOn || !mesh.clustered || material.tessellated() || material.furred()
			|| MaterialRules::drawClass(material) == ComponentsModule::DrawClass::Ground) {
			return false;
		}
		// The G-buffer's by the engine's vertex shader alone: a material's own reads its vertices as it will. A caster's is
		// the shadow pass's.
		return list == List::Shadow || material.vertexShader.empty() || material.vertexShader == ComponentsModule::DefaultGBufferVS;
	}

	uint32_t GpuScene::levelsIn(const DrawGroup& group, const RenderMeshData& mesh) {
		return group.clustered ? 1u : (std::max)(1u, mesh.lodCount);
	}

	void GpuScene::sendClusterTables(ListData& data, const List list) {
		data.clusterLayoutSent = data.layout;
		std::vector<SfeClusterBatch> batches;
		std::vector<SfeClusterDraw> draws;
		for (const auto& group : data.groups) {
			if (!group.clustered || group.clusterBatch >= group.batchCount) {
				continue;
			}
			const auto draw = static_cast<uint32_t>(draws.size());
			// Its clusters left out by their cones where the group's meshes are one-sided: the G-buffer's seen from behind
			// (DrawGroup::oneSided); a caster's wholly facing the light, where its side away from it alone is drawn (ShadowSide)
			// -- an opaque caster's, a cut-out one's holes being those of the side facing the light. A caster group holds
			// meshes of both kinds, and only a one-sided mesh's clusters have a cone (ClusterMesh): the rest cull nothing.
			const bool cones = list == List::GBuffer ? group.oneSided : !group.cutout && !group.transparent;
			draws.push_back({ group.firstBatch + group.clusterBatch, cones ? 1u : 0u });
			for (uint32_t local = 0; local < group.batchCount; ++local) {
				if (local != group.clusterBatch) {
					const uint32_t batch = group.firstBatch + local;
					batches.push_back({ batch, draw, data.batchMirror[batch].mesh, 0 });
				}
			}
		}
		mClusters->setTables(list == List::GBuffer ? SceneClusters::kGBuffer : SceneClusters::kShadow, batches, draws);
	}

	std::string GpuScene::fragmentVariant(const std::string& shader, const bool worded, const bool nearFade) {
		if (shader.empty()) {
			return shader;
		}
		const auto words = worded ? shader : withDefine(shader, "SFE_NO_WORDS");
		return nearFade ? words : withDefine(words, "SFE_NO_NEAR_FADE");
	}

	std::vector<ecss::EntityId> GpuScene::nearFadeEntities(const Math::Vec3& camera, const float cameraNear) const {
		const float reach = nearFadeReach(cameraNear);
		const float keep = 2.f * reach;
		std::vector<ecss::EntityId> near;
		const auto look = [&](const ecss::EntityId id) {
			const auto* placed = mPlaced.find(id);
			const auto entity = placed ? mSpots.end() : mSpots.find(id);
			if (!placed && entity == mSpots.end()) {
				return;
			}
			const auto spot = placed ? spotOf(*placed) : entity->second;
			// How far the camera is outside the box, 0 inside.
			const Math::Vec3 out{ (std::max)(std::abs(camera.x - spot.centre.x) - spot.half.x, 0.f),
				(std::max)(std::abs(camera.y - spot.centre.y) - spot.half.y, 0.f), (std::max)(std::abs(camera.z - spot.centre.z) - spot.half.z, 0.f) };
			const float distance = Math::length(out);
			if (distance <= reach || (distance <= keep && std::binary_search(mNearFade.begin(), mNearFade.end(), id))) {
				near.push_back(id);
			}
		};
		// The squares round the camera, each copy in every square its box covers; and the wide ones.
		for (int z = squareOf(camera.z - keep); z <= squareOf(camera.z + keep); ++z) {
			for (int x = squareOf(camera.x - keep); x <= squareOf(camera.x + keep); ++x) {
				if (const auto square = mSquares.find(squareKey(x, z)); square != mSquares.end()) {
					for (const auto id : square->second) {
						look(id);
					}
				}
			}
		}
		for (const auto id : mWide) {
			look(id);
		}
		std::sort(near.begin(), near.end());
		near.erase(std::unique(near.begin(), near.end()), near.end());
		return near;
	}

	GpuScene::Squares GpuScene::squaresOf(const Spot& spot) {
		// Wide where it covers too many squares, or where its box is not a number or past any square.
		const auto along = [](const float centre, const float half) {
			return std::floor((static_cast<double>(centre) + half) / kSquare) - std::floor((static_cast<double>(centre) - half) / kSquare) + 1.0;
		};
		Squares squares;
		squares.wide = !(along(spot.centre.x, spot.half.x) * along(spot.centre.z, spot.half.z) <= kWideSquares);
		if (!squares.wide) {
			squares.x0 = squareOf(spot.centre.x - spot.half.x);
			squares.x1 = squareOf(spot.centre.x + spot.half.x);
			squares.z0 = squareOf(spot.centre.z - spot.half.z);
			squares.z1 = squareOf(spot.centre.z + spot.half.z);
		}
		return squares;
	}

	void GpuScene::moveSpot(const ecss::EntityId id, const Spot* was, const Spot* now) {
		const auto from = was ? squaresOf(*was) : Squares{};
		const auto to = now ? squaresOf(*now) : Squares{};
		if (from == to) {
			return;
		}
		if (from.wide) {
			std::erase(mWide, id);
		}
		for (int z = from.z0; z <= from.z1; ++z) {
			for (int x = from.x0; x <= from.x1; ++x) {
				if (const auto square = mSquares.find(squareKey(x, z)); square != mSquares.end()) {
					std::erase(square->second, id);
					if (square->second.empty()) {
						mSquares.erase(square);
					}
				}
			}
		}
		if (to.wide) {
			mWide.push_back(id);
		}
		for (int z = to.z0; z <= to.z1; ++z) {
			for (int x = to.x0; x <= to.x1; ++x) {
				mSquares[squareKey(x, z)].push_back(id);
			}
		}
	}

	void GpuScene::setSpot(const ecss::EntityId id, const Spot& spot) {
		const auto [it, added] = mSpots.try_emplace(id, spot);
		moveSpot(id, added ? nullptr : &it->second, &spot);
		it->second = spot;
	}

	void GpuScene::dropSpot(const ecss::EntityId id) {
		if (const auto it = mSpots.find(id); it != mSpots.end()) {
			moveSpot(id, &it->second, nullptr);
			mSpots.erase(it);
		}
	}

	void GpuScene::spotEntity(const ecss::EntityId entity) {
		Math::Vec3 lo{ std::numeric_limits<float>::max() };
		Math::Vec3 hi{ std::numeric_limits<float>::lowest() };
		bool any = false;
		if (auto box = ECSHandler::registry().pinComponent<ComponentsModule::AABBComponent>(entity)) {
			std::shared_lock lock(box->mtx);
			for (const auto& aabb : box->aabbs) {
				for (int axis = 0; axis < 3; ++axis) {
					lo[axis] = (std::min)(lo[axis], aabb.center[axis] - aabb.extents[axis]);
					hi[axis] = (std::max)(hi[axis], aabb.center[axis] + aabb.extents[axis]);
				}
				any = true;
			}
		}
		if (any) {
			setSpot(entity, { (lo + hi) * 0.5f, (hi - lo) * 0.5f });
		}
		else {
			dropSpot(entity);
		}
	}

	uint32_t GpuScene::groupFor(const List list, const std::string& key, DrawGroup&& prototype) {
		auto& data = mLists[static_cast<size_t>(list)];
		const auto [it, inserted] = data.groupByKey.try_emplace(key, static_cast<uint32_t>(data.groups.size()));
		if (inserted) {
			prototype.firstBatch = static_cast<uint32_t>(data.batchMirror.size());
			prototype.batchCount = 0;
			data.groups.push_back(std::move(prototype));
			data.groupStates.push_back({});
			growGroup(data, it->second, 4);
			// A clustered group's batch the cluster pass writes its one command into (BatchKind::ClusterDraw): no instance joins it, the flat
			// cull leaves it.
			if (auto& group = data.groups[it->second]; group.clustered) {
				group.clusterBatch = group.batchCount++;
				const uint32_t global = group.firstBatch + group.clusterBatch;
				data.batchMirror[global] = { static_cast<uint32_t>(data.instanceMirror.size()), 0, 0, batchWord(BatchKind::ClusterDraw) };
				data.batchStates[global] = {};
				data.batchDirty.add(global, global + 1);
			}
		}
		return it->second;
	}

	void GpuScene::addInstance(std::vector<InstanceRef>& refs, const ecss::EntityId entity, const List list, const uint32_t group,
		const uint32_t batchKey, const SfeSceneInstance& record)
	{
		auto& data = mLists[static_cast<size_t>(list)];
		auto& groupState = data.groupStates[group];
		const uint32_t maxInstances = list == List::Transparent ? UINT32_MAX : kMaxBatchInstances;
		auto& keyBatches = data.groupStates[group].batchesByKey[batchKey];
		uint32_t local = UINT32_MAX;
		// The newest first: that is where instances were last added, and the others are usually full.
		for (auto it = keyBatches.rbegin(); it != keyBatches.rend(); ++it) {
			if (data.batchMirror[data.groups[group].firstBatch + *it].instanceCount < maxInstances) {
				local = *it;
				break;
			}
		}
		if (local == UINT32_MAX) {
			if (data.groups[group].batchCount == groupState.batchCapacity) {
				growGroup(data, group, groupState.batchCapacity * 2);
			}
			local = data.groups[group].batchCount++;
			keyBatches.push_back(local);
			const uint32_t global = data.groups[group].firstBatch + local;
			// A clustered group's culled as any, its copies then the cluster pass's jobs, none picked a level. The G-buffer's
			// ground (never clustered) known by each batch of every group of it.
			const auto& owner = data.groups[group];
			const uint32_t kind = batchWord(owner.clustered ? BatchKind::Clustered
				: list == List::GBuffer && owner.drawClass == ComponentsModule::DrawClass::Ground ? BatchKind::Ground : BatchKind::Plain);
			data.batchMirror[global] = { static_cast<uint32_t>(data.instanceMirror.size()), 0, record.mesh, kind };
			data.batchStates[global] = {};
		}

		const uint32_t global = data.groups[group].firstBatch + local;
		auto& state = data.batchStates[global];
		if (data.batchMirror[global].instanceCount == state.capacity) {
			growBatch(data, global, (std::min)((std::max)(state.capacity * 2, 4u), maxInstances));
		}
		auto& batch = data.batchMirror[global];
		const uint32_t slot = batch.instanceCount++;
		const uint32_t index = batch.firstInstance + slot;
		data.instanceMirror[index] = record;
		state.owners.push_back({ entity, static_cast<uint32_t>(refs.size()) });
		refs.push_back({ list, group, local, slot });
		++data.liveInstances;

		data.instanceDirty.add(index, index + 1);
		data.batchDirty.add(global, global + 1);
	}

	void GpuScene::removeInstance(const InstanceRef& ref) {
		auto& data = mLists[static_cast<size_t>(ref.list)];
		const uint32_t global = data.groups[ref.group].firstBatch + ref.batch;
		auto& batch = data.batchMirror[global];
		auto& state = data.batchStates[global];
		const uint32_t last = batch.instanceCount - 1;
		if (mMaterials) {
			mMaterials->release(data.instanceMirror[batch.firstInstance + ref.slot].material, true);
		}
		if (ref.slot != last) {
			// The last instance fills the hole, and its owner is told where it went.
			data.instanceMirror[batch.firstInstance + ref.slot] = data.instanceMirror[batch.firstInstance + last];
			const auto moved = state.owners[last];
			state.owners[ref.slot] = moved;
			mEntityRefs[moved.entity][moved.ref].slot = ref.slot;
			const uint32_t index = batch.firstInstance + ref.slot;
			data.instanceDirty.add(index, index + 1);
		}
		state.owners.pop_back();
		--batch.instanceCount;
		--data.liveInstances;
		data.batchDirty.add(global, global + 1);
	}

	void GpuScene::growBatch(ListData& data, const uint32_t batch, const uint32_t capacity) {
		auto& record = data.batchMirror[batch];
		const uint32_t start = static_cast<uint32_t>(data.instanceMirror.size());
		data.instanceMirror.resize(start + capacity);
		std::copy_n(data.instanceMirror.begin() + record.firstInstance, record.instanceCount, data.instanceMirror.begin() + start);
		record.firstInstance = start;
		data.ownedInstances += capacity - data.batchStates[batch].capacity;
		data.batchStates[batch].capacity = capacity;
		data.instanceDirty.add(start, start + capacity);
		data.batchDirty.add(batch, batch + 1);
	}

	void GpuScene::growGroup(ListData& data, const uint32_t group, const uint32_t capacity) {
		++data.layout;
		auto& draw = data.groups[group];
		const uint32_t first = static_cast<uint32_t>(data.batchMirror.size());
		data.batchMirror.resize(first + capacity);
		data.batchStates.resize(first + capacity);
		for (uint32_t i = 0; i < draw.batchCount; ++i) {
			data.batchMirror[first + i] = data.batchMirror[draw.firstBatch + i];
			data.batchStates[first + i] = std::move(data.batchStates[draw.firstBatch + i]);
			// The old slot stays behind as an empty batch: culled to a command with no instances, owning nothing.
			data.batchMirror[draw.firstBatch + i] = {};
			data.batchStates[draw.firstBatch + i] = {};
		}
		if (draw.batchCount) {
			data.batchDirty.add(draw.firstBatch, draw.firstBatch + draw.batchCount);
		}
		data.batchDirty.add(first, first + capacity);
		draw.firstBatch = first;
		data.ownedBatches += capacity - data.groupStates[group].batchCapacity;
		data.groupStates[group].batchCapacity = capacity;
	}

	void GpuScene::DirtyRanges::add(const uint32_t lo, const uint32_t hi) {
		// Merged across gaps this small: a separate upload costs more than resending the slots in between.
		constexpr uint32_t kMergeGap = 64;
		constexpr size_t kMaxRanges = 16;
		if (lo >= hi) {
			return;
		}
		auto it = std::lower_bound(ranges.begin(), ranges.end(), lo, [](const auto& range, uint32_t value) { return uint64_t{ range.second } + kMergeGap < value; });
		auto merged = std::make_pair(lo, hi);
		auto last = it;
		while (last != ranges.end() && last->first <= uint64_t{ hi } + kMergeGap) {
			merged.first = (std::min)(merged.first, last->first);
			merged.second = (std::max)(merged.second, last->second);
			++last;
		}
		it = ranges.erase(it, last);
		ranges.insert(it, merged);
		while (ranges.size() > kMaxRanges) {
			size_t closest = 0;
			for (size_t i = 1; i + 1 < ranges.size(); ++i) {
				if (ranges[i + 1].first - ranges[i].second < ranges[closest + 1].first - ranges[closest].second) {
					closest = i;
				}
			}
			ranges[closest].second = ranges[closest + 1].second;
			ranges.erase(ranges.begin() + static_cast<std::ptrdiff_t>(closest) + 1);
		}
	}

	void GpuScene::uploadList(ListData& data, const char* name) {
		auto* rhi = Engine::instance()->rhi();
		const auto upload = [&](BufferHandle& buffer, size_t& capacity, const size_t count, const size_t stride, const auto* bytes,
			DirtyRanges& dirty, auto& uploaded)
		{
			if (mTrackUploads) {
				uploaded.resize(count);
			}
			if (!buffer || count > capacity) {
				retire(buffer);
				capacity = roomWithSpare(count, 256);
				buffer = createBuffer(capacity * stride, BufferUsage::Storage, CpuAccess::None, nullptr, name, kSceneFrom);
				dirty.all();
			}
			for (const auto [lo, rangeHi] : dirty.ranges) {
				const uint32_t hi = (std::min)(rangeHi, static_cast<uint32_t>(count));
				if (lo < hi) {
					rhi->updateBuffer(buffer, lo * stride, (hi - lo) * stride, static_cast<const uint8_t*>(static_cast<const void*>(bytes)) + lo * stride);
					if (mTrackUploads) {
						std::copy(bytes + lo, bytes + hi, uploaded.begin() + lo);
					}
				}
			}
			dirty.ranges.clear();
		};
		upload(data.instances, data.instanceGpuCapacity, data.instanceMirror.size(), sizeof(SfeSceneInstance), data.instanceMirror.data(),
			data.instanceDirty, data.uploadedInstances);
		upload(data.batches, data.batchGpuCapacity, data.batchMirror.size(), sizeof(SfeBatch), data.batchMirror.data(),
			data.batchDirty, data.uploadedBatches);
		data.instanceCount = static_cast<uint32_t>(data.instanceMirror.size());
		// None to cull where nothing is in it, whatever the batches were made for: they stay for what comes next, and a list
		// that once had something was culled and drawn empty ever after (the outlines, their targets with them).
		const bool any = data.liveInstances > 0 || !data.bins.empty();
		data.batchCount = any ? static_cast<uint32_t>(data.batchMirror.size()) : 0u;
	}
	SfeCullView GpuScene::frustumParams(const FrustumModule::Frustum& frustum) const {
		SfeCullView params{};
		params.shapeCount = 6;
		setPlane(params.shapes[0], frustum.leftFace);
		setPlane(params.shapes[1], frustum.rightFace);
		setPlane(params.shapes[2], frustum.topFace);
		setPlane(params.shapes[3], frustum.bottomFace);
		setPlane(params.shapes[4], frustum.nearFace);
		setPlane(params.shapes[5], frustum.farFace);
		return params;
	}

	bool GpuScene::cullFrustum(const CommandListHandle cmd, const List list, View& view, const FrustumModule::Frustum& frustum) {
		auto params = frustumParams(frustum);
		return cull(cmd, list, view, params);
	}

	bool GpuScene::cullFrustum(const CommandListHandle cmd, const List list, View& view, const FrustumModule::Frustum& frustum, const ScreenBox& screen) {
		auto params = frustumParams(frustum);
		params.viewProj = screen.viewProj;
		params.screenMeasured = 1;
		params.screenWidth = screen.width;
		params.screenHeight = screen.height;
		return cull(cmd, list, view, params);
	}

	bool GpuScene::cullShadowCasters(const CommandListHandle cmd, View& view, const FrustumModule::Frustum& volume,
		const FrustumModule::Frustum* camera, const Math::Vec3& lightTravel, const float texelsPerMetre) {
		return cullShadowCasters(cmd, { ShadowCasters{ &view, volume, camera, texelsPerMetre } }, lightTravel);
	}

	bool GpuScene::cullShadowCasters(const CommandListHandle cmd, const std::vector<ShadowCasters>& cascades, const Math::Vec3& lightTravel) {
		if (cascades.empty()) {
			return false;
		}
		std::vector<int> slots(cascades.size());
		const float travel = Math::length(lightTravel);
		const ShadowSide away = travel > 0.f ? ShadowSide{ ShadowSide::Light::Way, lightTravel / travel } : ShadowSide{};
		// The cascades' walks of the scene's tree recorded together (SceneCopies::beginWalks), and their cluster passes after.
		mCopies->beginWalks();
		mClusters->beginViews();
		for (size_t i = 0; i < cascades.size(); ++i) {
			const auto& cascade = cascades[i];
			auto params = frustumParams(cascade.volume);
			if (cascade.camera) {
				const auto& camera = *cascade.camera;
				for (const auto* plane : { &camera.leftFace, &camera.rightFace, &camera.topFace, &camera.bottomFace, &camera.nearFace, &camera.farFace }) {
					// Travelling with the light never takes a point further inside this plane: a caster wholly outside it
					// casts nowhere inside. A metre of margin for the jitter and the cascade's own padding.
					if (Math::dot(plane->normal, lightTravel) <= 0.f && params.shapeCount < kMaxSpheres) {
						auto widened = *plane;
						widened.distance += 1.f;
						setPlane(params.shapes[params.shapeCount], widened);
						++params.shapeCount;
					}
				}
				// And along the light through the edges of it the light grazes: by its faces alone, what stood beside the
				// view up-light of it, its shadow falling past the view's sides, was drawn the cascade's width across. The
				// cascades' switch (CascadedShadowPass, "only the view") turns this off with the rest, to compare.
				static bool& onlyTheView = SFE::Params::value("Shadows", "only the view", true);
				for (auto plane : onlyTheView ? grazedPlanes(camera, lightTravel) : std::vector<FrustumModule::Plane>{}) {
					if (params.shapeCount < kMaxSpheres) {
						plane.distance += 1.f;
						setPlane(params.shapes[params.shapeCount], plane);
						++params.shapeCount;
					}
				}
			}
			params.texelsPerMetre = cascade.texelsPerMetre;
			// Half a texel across: a caster that small rarely covers a texel centre at all, so the map is the same
			// without it.
			params.minTexels = 0.5f;
			slots[i] = dispatchCull(cmd, List::Shadow, *cascade.view, params, cascade.sideAway ? away : ShadowSide{});
			if (slots[i] < 0) {
				mCopies->endWalks(cmd);
				mClusters->endViews(cmd);
				copyCensus(cmd);
				return false;
			}
		}
		mCopies->endWalks(cmd);
		mClusters->endViews(cmd);
		copyCensus(cmd);
		auto* rhi = Engine::instance()->rhi();
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
		std::vector<std::pair<View*, uint32_t>> packed;
		for (size_t i = 0; i < cascades.size(); ++i) {
			packed.emplace_back(cascades[i].view, static_cast<uint32_t>(slots[i]));
		}
		pack(cmd, mLists[static_cast<size_t>(List::Shadow)], packed, false);
		// The draws' commands and instances, and the cluster pass's indices (SceneClusters) read as a draw's.
		rhi->cmdPipelineBarrier(cmd, {
			PipelineStage::Compute,
			PipelineStage::DrawIndirect | PipelineStage::VertexInput | PipelineStage::VertexShader,
			AccessMask::ShaderWrite,
			AccessMask::IndirectCommandRead | AccessMask::IndexRead | AccessMask::ShaderRead,
		});
		return true;
	}

	bool GpuScene::cullVisibleLastFrame(const CommandListHandle cmd, const List list, View& view, const FrustumModule::Frustum& frustum) {
		auto params = frustumParams(frustum);
		params.occlusion = kOcclusion ? 1 : 0;
		return cull(cmd, list, view, params);
	}

	bool GpuScene::cullOccluded(const CommandListHandle cmd, const List list, View& view, const FrustumModule::Frustum& frustum, const Math::Mat4& viewProj) {
		if (!view.pyramid || !kOcclusion) {
			return false;
		}
		auto params = frustumParams(frustum);
		params.viewProj = viewProj;
		// The pyramid this phase is tested against is the next frame's first phase's, and so is its matrix.
		std::memcpy(view.pyramidViewProj, &viewProj, sizeof(view.pyramidViewProj));
		view.pyramidKept = true;
		params.occlusion = 2;
		return cull(cmd, list, view, params);
	}

	void GpuScene::buildDepthPyramid(const CommandListHandle cmd, View& view, const TextureHandle depth, const SamplerHandle sampler, const uint32_t width, const uint32_t height,
		const uint32_t layer) {
		const ReleasedWhenIdle released; // the view's own, let go of with it (View)
		auto* rhi = Engine::instance()->rhi();
		if (!mHizPipeline || !depth || width == 0 || height == 0) {
			return;
		}
		// Level 0 is half the texture, and every level halves the one before, rounding down, to 1x1.
		const auto levelSize = [&](uint32_t level) {
			uint32_t w = (std::max)(width >> 1, 1u);
			uint32_t h = (std::max)(height >> 1, 1u);
			while (level--) {
				w = (std::max)(w >> 1, 1u);
				h = (std::max)(h >> 1, 1u);
			}
			return std::make_pair(w, h);
		};
		if (!view.pyramid || view.depthWidth != width || view.depthHeight != height) {
			view.depthWidth = width;
			view.depthHeight = height;
			view.levels = 0;
			size_t total = 0;
			while (view.levels < view.levelOffsets.size()) {
				const auto [w, h] = levelSize(view.levels);
				view.levelOffsets[view.levels++] = static_cast<uint32_t>(total);
				total += size_t{ w } * h;
				if (w == 1 && h == 1) {
					break;
				}
			}
			retire(view.pyramid);
			view.pyramid = createBuffer(total * sizeof(float), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene depth pyramid");
		}

		const uint32_t slot = frameSlot();
		if (view.pyramidSets.size() < frameSlots()) {
			view.pyramidSets.resize(frameSlots());
			view.pyramidBoundIds.resize(frameSlots());
		}
		if (!view.pyramidSets[slot]) {
			view.pyramidSets[slot] = rhi->allocateDescriptorSet(mHizLayout);
		}
		const bool fromArray = layer != UINT32_MAX;
		const std::array<uint32_t, 3> ids = { depth.id, view.pyramid.id, fromArray ? 1u : 0u };
		if (ids != view.pyramidBoundIds[slot]) {
			view.pyramidBoundIds[slot] = ids;
			rhi->updateDescriptorSets({
				{ .set = view.pyramidSets[slot], .binding = 1, .images{ { fromArray ? mEmptyDepth : depth, fromArray ? mEmptySampler : sampler } } },
				{ .set = view.pyramidSets[slot], .binding = 2, .buffers{ { view.pyramid } } },
				{ .set = view.pyramidSets[slot], .binding = 3, .images{ { fromArray ? depth : mEmptyDepthArray, fromArray ? sampler : mEmptySampler } } },
			});
		}

		rhi->cmdBindPipeline(cmd, mHizPipeline);
		rhi->cmdBindDescriptorSets(cmd, mHizPipeline, 0, &view.pyramidSets[slot], 1);
		for (uint32_t level = 0; level < view.levels; ++level) {
			SfeHizStep step{};
			const auto [w, h] = levelSize(level);
			if (level == 0) {
				step.fromTexture = fromArray ? 2u : 1u;
				step.layer = fromArray ? layer : 0u;
				step.srcWidth = width;
				step.srcHeight = height;
			}
			else {
				std::tie(step.srcWidth, step.srcHeight) = levelSize(level - 1);
				step.srcOffset = view.levelOffsets[level - 1];
			}
			step.dstOffset = view.levelOffsets[level];
			step.dstWidth = w;
			step.dstHeight = h;
			rhi->cmdPushConstants(cmd, mHizPipeline, ShaderStage::Compute, &step, sizeof(step));
			rhi->cmdDispatch(cmd, (w + kLocalSize - 1) / kLocalSize, (h + kLocalSize - 1) / kLocalSize, 1);
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead });
		}
	}

	bool GpuScene::cullSpheres(const CommandListHandle cmd, const List list, View& view, const std::vector<Math::Vec4>& spheres) {
		const auto count = static_cast<uint32_t>((std::min)(spheres.size(), size_t{ kMaxSpheres }));
		SfeCullView params{};
		params.mode = 1;
		params.shapeCount = count;
		for (uint32_t i = 0; i < count; ++i) {
			params.shapes[i] = spheres[i];
		}
		return count != 0 && cull(cmd, list, view, params);
	}

	// Where the levels are chosen from, and how many pixels of screen height a unit of radius covers a unit
	// away (sfe_lod.glsl's screen, not the frame's). The player's camera and projection whatever the view being culled: a
	// shadow cascade picking its levels from the light would put the coarsest mesh in the shadow directly under the camera.
	void GpuScene::fillLodOrigin(SfeCullView& params) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		if (!renderSystem) {
			return;
		}
		const auto& data = renderSystem->getRenderData();
		params.lodOrigin[0] = data.mCameraPos.x;
		params.lodOrigin[1] = data.mCameraPos.y;
		params.lodOrigin[2] = data.mCameraPos.z;
		params.lodOrigin[3] = LodRule::sfeLodPixelsPerUnit(data.current.projection[1][1]);
		params.lodPixels = (std::max)(data.graphics.lodPixels, 0.01f);
		params.lodLostPixels = (std::max)(data.graphics.lodLostPixels, 0.01f);
	}

	uint32_t GpuScene::prepareView(View& view, const uint32_t instances, const uint32_t commands, const SfeCullView& params) {
		auto* rhi = Engine::instance()->rhi();
		if (!view.visible || view.visibleCapacity < instances) {
			retire(view.visible);
			view.visibleCapacity = roomWithSpare(instances, 1);
			view.visible = createBuffer(view.visibleCapacity * 4 * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene visible");
		}
		if (!view.commands || view.commandCapacity < commands) {
			retire(view.commands);
			view.commandCapacity = roomWithSpare(commands, 1);
			view.commands = createBuffer(view.commandCapacity * kCommandStride, BufferUsage::Storage | BufferUsage::Indirect, CpuAccess::None, nullptr, "GpuScene commands");
		}

		const uint32_t slot = frameSlot() * 2 + (params.occlusion == 2 ? 1u : 0u);
		if (view.params.size() < frameSlots() * 2) {
			view.params.resize(frameSlots() * 2);
			view.sets.resize(frameSlots() * 2);
			view.boundIds.resize(frameSlots() * 2);
		}
		if (!view.params[slot]) {
			view.params[slot] = createBuffer(sizeof(SfeCullView), BufferUsage::Storage, CpuAccess::Write, nullptr, "GpuScene view");
		}
		rhi->updateBuffer(view.params[slot], 0, sizeof(params), &params);
		return slot;
	}

	bool GpuScene::cullFrusta(const CommandListHandle cmd, const List list, const std::vector<View*>& views,
		const std::vector<FrustumModule::Frustum>& frusta, const std::vector<ShadowSide>& sides) {
		const size_t count = (std::min)(views.size(), frusta.size());
		std::vector<int> slots(count);
		// The views' walks of the scene's tree recorded together (SceneCopies::beginWalks), and their cluster passes after.
		mCopies->beginWalks();
		mClusters->beginViews();
		for (size_t i = 0; i < count; ++i) {
			auto params = frustumParams(frusta[i]);
			slots[i] = dispatchCull(cmd, list, *views[i], params, i < sides.size() ? sides[i] : ShadowSide{});
			if (slots[i] < 0) {
				mCopies->endWalks(cmd);
				mClusters->endViews(cmd);
				copyCensus(cmd);
				return false;
			}
		}
		mCopies->endWalks(cmd);
		mClusters->endViews(cmd);
		copyCensus(cmd);
		if (count == 0) {
			return false;
		}
		auto* rhi = Engine::instance()->rhi();
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
		std::vector<std::pair<View*, uint32_t>> packed;
		for (size_t i = 0; i < count; ++i) {
			packed.emplace_back(views[i], static_cast<uint32_t>(slots[i]));
		}
		pack(cmd, mLists[static_cast<size_t>(list)], packed, false);
		// The draws' commands and instances, and the cluster pass's indices (SceneClusters) read as a draw's.
		rhi->cmdPipelineBarrier(cmd, {
			PipelineStage::Compute,
			PipelineStage::DrawIndirect | PipelineStage::VertexInput | PipelineStage::VertexShader,
			AccessMask::ShaderWrite,
			AccessMask::IndirectCommandRead | AccessMask::IndexRead | AccessMask::ShaderRead,
		});
		return true;
	}

	bool GpuScene::cull(const CommandListHandle cmd, const List list, View& view, SfeCullView& params) {
		const int slot = dispatchCull(cmd, list, view, params, ShadowSide{});
		copyCensus(cmd);
		if (slot < 0) {
			return false;
		}
		auto* rhi = Engine::instance()->rhi();
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
		pack(cmd, mLists[static_cast<size_t>(list)], { { &view, static_cast<uint32_t>(slot) } }, params.occlusion == 2);
		// The draws' commands and instances, and the cluster pass's indices (SceneClusters) read as a draw's.
		rhi->cmdPipelineBarrier(cmd, {
			PipelineStage::Compute,
			PipelineStage::DrawIndirect | PipelineStage::VertexInput | PipelineStage::VertexShader,
			AccessMask::ShaderWrite,
			AccessMask::IndirectCommandRead | AccessMask::IndexRead | AccessMask::ShaderRead,
		});
		return true;
	}

	int GpuScene::dispatchCull(const CommandListHandle cmd, const List list, View& view, SfeCullView& params, const ShadowSide& side) {
		const ReleasedWhenIdle released; // the view's own, let go of with it (View)
		view.touched();
		// The view's depth pyramid as every cull reads it (sfe_view_cull.glsl), wherever it has one: the second phase is tested
		// against it, and the clusters' first against the one kept from the last frame, by the matrix that one was made by.
		if (view.pyramid) {
			params.depthWidth = view.depthWidth;
			params.depthHeight = view.depthHeight;
			params.levels = view.levels;
			std::copy(view.levelOffsets.begin(), view.levelOffsets.end(), params.levelOffsets);
		}
		const auto& data = mLists[static_cast<size_t>(list)];
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const auto transforms = renderSystem ? renderSystem->transformsBuffer() : BufferHandle{};
		const auto bones = renderSystem ? renderSystem->bonesBuffer() : BufferHandle{};
		if (data.batchCount == 0 || !mCullPipeline || !mMeshes || !transforms || !bones) {
			return -1;
		}
		auto* rhi = Engine::instance()->rhi();
		params.batchCount = data.batchCount;
		const bool occlusion = params.occlusion != 0;
		if (occlusion && (!view.lastVisible || view.lastVisibleCapacity < data.instanceCount)) {
			// Starts with anything in it: that only picks the phase an instance is drawn in, for one frame.
			retire(view.lastVisible);
			view.lastVisibleCapacity = roomWithSpare(data.instanceCount, 1);
			view.lastVisible = createBuffer(view.lastVisibleCapacity * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene last visible");
		}
		fillLodOrigin(params);
		params.lodBias = view.lodBias;
		if (list == List::Shadow) {
			params.lodPixels = (std::max)(kShadowLodPixels, 0.01f);
			params.lodLostPixels = (std::max)(kShadowLodLostPixels, 0.01f);
		}
		// Grown as the error budget asks: the levels' errors here, the voxels' with the tree's walk below.
		params.lodPixels *= mBudget.scale();
		params.lodLostPixels *= mBudget.scale();
		// The camera's views alone: a caster's speck is the cascades' (minTexels), and an outline is drawn whatever its size.
		if (list == List::GBuffer || list == List::Transparent) {
			auto* window = Engine::instance()->getWindow();
			const float lines = window ? static_cast<float>((std::max)(1, window->getScreenData().postH)) : 1080.f;
			params.leastPixels = kLeastPixels * 1080.f / lines;
		}
		// The G-buffer only: the shadow views draw the ground a level or two coarser already, and the patch's host as any.
		if (list == List::GBuffer) {
			params.groundLodDistance = renderSystem->getRenderData().graphics.terrainLodDistance;
			const auto& patch = terrainPatch();
			params.patchHost = patch.host;
			params.patchSquare[0] = patch.square.x;
			params.patchSquare[1] = patch.square.y;
			params.patchSquare[2] = patch.square.z;
		}
		view.secondPhaseOffset = data.batchCount;
		const uint32_t commands = occlusion ? data.batchCount * 2 : data.batchCount;
		// The copies in the scene's tree after the lists' instances in the visible ones, as many as its walks of this view
		// asked room for.
		const uint32_t treeList = list == List::GBuffer ? SceneCopies::kGBuffer : list == List::Shadow ? SceneCopies::kShadow : SceneCopies::kNone;
		const bool walks = treeList != SceneCopies::kNone && mCopies->binCount(treeList) > 0;
		const uint32_t treeSlot = frameSlot() * 2 + (params.occlusion == 2 ? 1u : 0u);
		// The clusters of the clustered groups between the two, as many as its cluster passes asked room for (the same in
		// both phases of a frame).
		const bool clustered = treeList != SceneCopies::kNone && mClusters->drawCount(treeList) > 0;
		const uint32_t clusterRegion = clustered
			? mClusters->prepare(view.clusters, frameSlot(), params.occlusion != 2) : 0u;
		const uint32_t region = walks ? mCopies->prepare(view.tree, treeSlot) : 0u;
		const uint32_t slot = prepareView(view, data.instanceCount + clusterRegion + region, commands, params);
		if (!view.culled || view.culledCapacity < commands) {
			retire(view.culled);
			view.culledCapacity = roomWithSpare(commands, 1);
			view.culled = createBuffer(view.culledCapacity * kCommandStride, BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene culled");
		}
		if (!view.sets[slot]) {
			view.sets[slot] = rhi->allocateDescriptorSet(mCullLayout);
		}
		const auto lastVisible = occlusion ? view.lastVisible : mEmptyBuffer;
		const auto pyramid = params.occlusion == 2 ? view.pyramid : mEmptyBuffer;
		// Started each cull with least past most, and the screen's size after the box for whoever reads it.
		view.screenBox = {};
		if (params.screenMeasured != 0) {
			if (view.screenBoxes.size() < view.params.size()) {
				view.screenBoxes.resize(view.params.size());
			}
			if (!view.screenBoxes[slot]) {
				view.screenBoxes[slot] = createBuffer(8 * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::Write, nullptr, "GpuScene screen box");
			}
			const uint32_t start[8] = { UINT32_MAX, UINT32_MAX, 0u, 0u, params.screenWidth, params.screenHeight, 0u, 0u };
			rhi->updateBuffer(view.screenBoxes[slot], 0, sizeof(start), start);
			view.screenBox = view.screenBoxes[slot];
		}
		const auto screenBox = view.screenBox ? view.screenBox : mEmptyBuffer;

		// Rewritten only when a buffer was replaced: a write to a set that is already bound costs a copy.
		const auto reach = mReachBuffer ? mReachBuffer : mEmptyBuffer;
		const std::array<uint32_t, 12> ids = { transforms.id, mMeshes.id, data.instances.id, data.batches.id, view.visible.id, view.culled.id, view.params[slot].id, lastVisible.id, pyramid.id, bones.id, screenBox.id, reach.id };
		if (ids != view.boundIds[slot]) {
			view.boundIds[slot] = ids;
			const auto set = view.sets[slot];
			rhi->updateDescriptorSets({
				{ .set = set, .binding = 1, .buffers{ { transforms } } },
				{ .set = set, .binding = 2, .buffers{ { bones } } },
				{ .set = set, .binding = 26, .buffers{ { mMeshes } } },
				{ .set = set, .binding = 27, .buffers{ { data.instances } } },
				{ .set = set, .binding = 28, .buffers{ { data.batches } } },
				{ .set = set, .binding = 29, .buffers{ { view.visible } } },
				{ .set = set, .binding = 30, .buffers{ { view.culled } } },
				{ .set = set, .binding = 31, .buffers{ { view.params[slot] } } },
				{ .set = set, .binding = 32, .buffers{ { lastVisible } } },
				{ .set = set, .binding = 33, .buffers{ { pyramid } } },
				{ .set = set, .binding = 39, .buffers{ { screenBox } } },
				{ .set = set, .binding = 34, .buffers{ { reach } } },
			});
		}

		rhi->cmdBindPipeline(cmd, mCullPipeline);
		rhi->cmdBindDescriptorSets(cmd, mCullPipeline, 0, &view.sets[slot], 1);
		rhi->cmdDispatch(cmd, (data.batchCount + kLocalSize - 1) / kLocalSize, 1, 1);
		view.list = list;

		// The tree's walk of the same view: its bins' commands written after the cull's, its copies into the region.
		if (walks && renderSystem) {
			const auto& render = renderSystem->getRenderData();
			SceneCopies::CullInputs in;
			in.list = treeList;
			in.slot = treeSlot;
			in.occlusion = params.occlusion;
			in.transforms = transforms;
			in.meshes = mMeshes;
			in.cullView = view.params[slot];
			in.pyramid = pyramid;
			in.visible = view.visible;
			in.commands = view.culled;
			in.region = data.instanceCount + clusterRegion;
			in.cull.spheres = params.mode == 1;
			in.cull.shapeCount = (std::min)(params.shapeCount, static_cast<uint32_t>(in.cull.shapes.size()));
			for (uint32_t i = 0; i < in.cull.shapeCount; ++i) {
				in.cull.shapes[i] = params.shapes[i];
			}
			in.cull.mask = 1u << treeList;
			in.cull.from = { params.lodOrigin[0], params.lodOrigin[2] };
			in.cull.texelsPerMetre = params.texelsPerMetre;
			in.cull.minTexels = params.minTexels;
			in.cull.eye = { params.lodOrigin[0], params.lodOrigin[1], params.lodOrigin[2] };
			in.cull.pixelsPerUnit = params.lodOrigin[3];
			in.cull.leastPixels = params.leastPixels;
			in.eye = { params.lodOrigin[0], params.lodOrigin[1], params.lodOrigin[2] };
			const auto& viewMatrix = render.current.view;
			in.forward = -Math::Vec3{ viewMatrix[0][2], viewMatrix[1][2], viewMatrix[2][2] };
			in.nearPlane = render.cameraProjection.getNear();
			// A shadow map measures its voxels in its texels, every other view in the pixels of the player's camera.
			in.perspective = params.texelsPerMetre == 0.f;
			in.pixelsPerUnit = in.perspective ? params.lodOrigin[3] : params.texelsPerMetre;
			// The meshes' memory past its budget lets the far forms show more (MeshStreaming::pressure): seen from the camera.
			in.threshold = (in.perspective ? kVoxelPixels * MeshStreaming::pressure() : kVoxelTexels) * std::exp2(static_cast<float>(params.lodBias))
				* mBudget.scale();
			// A pixel of the picture in the threshold's pixels, those of a screen 1080 lines high (a flat view's texel is none):
			// the most an impostor's texel shows as to be as sharp as the triangles -- what the atlas's room left goes to. The
			// picture's pixel as a surface's texture is read by: the resolve's output's where it draws the render up
			// (ViewportData::postH, which the textures' finer reads follow, detail.x); none without a window.
			auto* window = Engine::instance()->getWindow();
			const float lines = window ? static_cast<float>((std::max)(1, window->getScreenData().postH)) : 1080.f;
			in.sharp = in.perspective ? 1080.f / lines * std::exp2(static_cast<float>(params.lodBias)) : 0.f;
			in.nearFade = list == List::GBuffer ? nearFadeReach(in.nearPlane) : 0.f;
			mCopies->cull(cmd, view.tree, in);
		}

		// The cluster pass of the same view, after the cull and the walk: the clustered groups' copies, theirs, as clusters.
		if (clustered && renderSystem) {
			SceneClusters::CullInputs in;
			in.list = treeList;
			in.frameSlot = frameSlot();
			in.phase = params.occlusion;
			in.transforms = transforms;
			in.meshes = mMeshes;
			in.bones = bones;
			in.cullView = view.params[slot];
			in.visible = view.visible;
			in.commands = view.culled;
			in.region = data.instanceCount;
			in.phaseOffset = params.occlusion == 2 ? view.secondPhaseOffset : 0u;
			in.eye = { params.lodOrigin[0], params.lodOrigin[1], params.lodOrigin[2] };
			in.pixelsPerUnit = params.lodOrigin[3];
			in.nearPlane = renderSystem->getRenderData().cameraProjection.getNear();
			// The levels' rule's numbers: the camera's pixels, a shadow view's own, each grown by the budget (above), and
			// the same for what a level has lost.
			in.threshold = params.lodPixels;
			in.lostThreshold = params.lodLostPixels;
			in.texelsPerMetre = params.texelsPerMetre;
			in.lodBias = params.lodBias;
			// A view of the camera's is one with occlusion: its eye the clusters seen from behind are told by. A shadow
			// view's light the clusters wholly facing it are told by, where a closed caster is drawn by its side away
			// from the light (ShadowSide).
			if (params.occlusion != 0) {
				in.cones = SceneClusters::Cones::FacingAway;
				in.coneEye = in.eye;
			}
			else if (list == List::Shadow && side.light != ShadowSide::Light::None) {
				in.cones = SceneClusters::Cones::FacingLight;
				in.coneEye = side.at;
				in.coneWay = side.light == ShadowSide::Light::Way;
			}
			// The first phase against the pyramid the view kept, by the matrix it was made by; the second against the one
			// just made of the first's depth. A cluster hidden in the first is tried again in the second (sfeClusterSeen).
			const bool kept = params.occlusion == 1 && view.pyramidKept && view.pyramid;
			in.occlusion = params.occlusion == 2 || kept;
			in.pyramid = in.occlusion ? view.pyramid : BufferHandle{};
			std::memcpy(in.occlusionViewProj, params.occlusion == 2 ? static_cast<const void*>(&params.viewProj) : view.pyramidViewProj, sizeof(in.occlusionViewProj));
			mClusters->cull(cmd, view.clusters, in);
		}

		// The census (DrawCensus.h): this cull's commands copied out with what each batch draws. An occlusion cull's first
		// phase is taken with its second, whose commands follow its own in the same buffer.
		auto& c = census();
		std::lock_guard lock(c.mutex);
		if (c.taking && params.occlusion != 1) {
			CensusTake take;
			take.list = list;
			take.texelsPerMetre = params.texelsPerMetre;
			take.lodBias = params.lodBias;
			take.batchCount = data.batchCount;
			take.commands = commands;
			take.mesh.resize(data.batchCount);
			take.entity.resize(data.batchCount);
			take.group.resize(data.batchCount);
			for (uint32_t b = 0; b < data.batchCount && b < data.batchMirror.size(); ++b) {
				take.mesh[b] = data.batchMirror[b].kind == batchWord(BatchKind::ClusterDraw) ? kCensusClusters : data.batchMirror[b].mesh;
				take.entity[b] = b < data.batchStates.size() && !data.batchStates[b].owners.empty() ? data.batchStates[b].owners.front().entity : 0;
			}
			for (const auto& group : data.groups) {
				const auto slash = group.fragmentShader.find_last_of("/\\");
				const auto name = (group.fragmentShader.empty() ? std::string("caster") : group.fragmentShader.substr(slash == std::string::npos ? 0 : slash + 1))
					+ (group.cutout ? " cutout" : "");
				for (uint32_t b = group.firstBatch; b < group.firstBatch + group.batchCount && b < data.batchCount; ++b) {
					take.group[b] = name;
				}
			}
			// Not Storage: a host buffer of a megabyte or more would be put in device memory (VulkanRHI::createBuffer).
			// Copied once the cluster passes of the views culled with this one have written their commands (copyCensus).
			take.copy = createBuffer(size_t{ commands } * kCommandStride, BufferUsage::None, CpuAccess::Read, nullptr, "GpuScene census");
			c.copies.push_back({ view.culled, take.copy, size_t{ commands } * kCommandStride });
			c.takes.push_back(std::move(take));
		}
		return static_cast<int>(slot);
	}

	void GpuScene::pack(const CommandListHandle cmd, const ListData& data, const std::vector<std::pair<View*, uint32_t>>& views, const bool secondPhase) {
		const ReleasedWhenIdle released; // the view's own, let go of with it (View)
		auto* rhi = Engine::instance()->rhi();
		const auto groups = static_cast<uint32_t>(data.groups.size());
		if (groups == 0 || views.empty()) {
			return;
		}
		// Each group's commands 256 to a stretch (sfe_gpu_pack.glsl), one stretch for a group with none so that its
		// count is written.
		constexpr uint32_t kStretch = kSfePackStretch;
		constexpr uint32_t kHead = sizeof(SfePackHead) / sizeof(uint32_t);
		std::vector<uint32_t> words(kHead + groups * 4);
		uint32_t stretches = 0;
		for (uint32_t g = 0; g < groups; ++g) {
			words[kHead + g * 4] = data.groups[g].firstBatch;
			words[kHead + g * 4 + 1] = data.groups[g].batchCount;
			words[kHead + g * 4 + 2] = stretches;
			stretches += (std::max)((data.groups[g].batchCount + kStretch - 1) / kStretch, 1u);
		}
		SfePackHead head{};
		head.groupCount = groups;
		head.stretchCount = stretches;
		for (const auto& [view, slot] : views) {
			if (!view->counts || view->countCapacity < groups * 2) {
				retire(view->counts);
				view->countCapacity = groups * 2 + 32;
				view->counts = createBuffer(view->countCapacity * sizeof(uint32_t), BufferUsage::Storage | BufferUsage::Indirect, CpuAccess::None, nullptr, "GpuScene counts");
			}
			if (!view->stretchSums || view->stretchCapacity < stretches * 2) {
				retire(view->stretchSums);
				view->stretchCapacity = stretches * 2 + 64;
				view->stretchSums = createBuffer(view->stretchCapacity * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene stretch sums");
			}
			if (view->packCapacity < groups) {
				for (auto& params : view->packParams) {
					retire(params);
					params = {};
				}
				view->packCapacity = groups + 16;
			}
			if (view->packParams.size() < view->params.size()) {
				view->packParams.resize(view->params.size());
				view->packSets.resize(view->params.size());
				view->packBoundIds.resize(view->params.size());
			}
			if (!view->packParams[slot]) {
				view->packParams[slot] = createBuffer((kHead + view->packCapacity * 4) * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::Write, nullptr, "GpuScene pack");
			}
			head.commandOffset = secondPhase ? view->secondPhaseOffset : 0u;
			head.countOffset = secondPhase ? groups : 0u;
			head.sumOffset = secondPhase ? stretches : 0u;
			std::memcpy(words.data(), &head, sizeof(head));
			rhi->updateBuffer(view->packParams[slot], 0, words.size() * sizeof(uint32_t), words.data());
			if (!view->packSets[slot]) {
				view->packSets[slot] = rhi->allocateDescriptorSet(mPackLayout);
			}
			const std::array<uint32_t, 5> ids = { view->culled.id, view->counts.id, view->packParams[slot].id, view->commands.id, view->stretchSums.id };
			if (ids != view->packBoundIds[slot]) {
				view->packBoundIds[slot] = ids;
				rhi->updateDescriptorSets({
					{ .set = view->packSets[slot], .binding = 30, .buffers{ { view->culled } } },
					{ .set = view->packSets[slot], .binding = 34, .buffers{ { view->counts } } },
					{ .set = view->packSets[slot], .binding = 35, .buffers{ { view->packParams[slot] } } },
					{ .set = view->packSets[slot], .binding = 36, .buffers{ { view->commands } } },
					{ .set = view->packSets[slot], .binding = 37, .buffers{ { view->stretchSums } } },
				});
			}
		}
		// Every view's stretches counted, then every view's written after what its group's stretches before keep.
		rhi->cmdBindPipeline(cmd, mPackCountPipeline);
		for (const auto& [view, slot] : views) {
			rhi->cmdBindDescriptorSets(cmd, mPackCountPipeline, 0, &view->packSets[slot], 1);
			rhi->cmdDispatch(cmd, stretches, 1, 1);
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead });
		rhi->cmdBindPipeline(cmd, mPackPipeline);
		for (const auto& [view, slot] : views) {
			rhi->cmdBindDescriptorSets(cmd, mPackPipeline, 0, &view->packSets[slot], 1);
			rhi->cmdDispatch(cmd, stretches, 1, 1);
		}
	}

	bool GpuScene::sortTransparent(const CommandListHandle cmd, View& view, const uint32_t group, const FrustumModule::Frustum& frustum,
		const Math::Vec3& cameraPos, const Math::Vec3& viewDir) {
		const ReleasedWhenIdle released; // the view's own, let go of with it (View)
		const auto& data = mLists[static_cast<size_t>(List::Transparent)];
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const auto transforms = renderSystem ? renderSystem->transformsBuffer() : BufferHandle{};
		const auto [base, count] = transparentRange(group);
		if (count == 0 || !mGlassPipeline || !mMeshes || !transforms) {
			return false;
		}
		auto* rhi = Engine::instance()->rhi();

		const uint32_t sides = count * 2; // each copy's inner side and its outer one
		uint32_t padded = 1;
		while (padded < sides) {
			padded <<= 1;
		}
		if (!view.keys || view.keyCapacity < padded) {
			retire(view.keys);
			view.keyCapacity = padded;
			view.keys = createBuffer(padded * 2 * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene transparent keys");
		}

		// The view's planes, and the camera its glass is sorted from (gpu_glass.cs: along viewDir, in its step).
		auto params = frustumParams(frustum);
		for (int i = 0; i < 3; ++i) {
			params.lodOrigin[i] = cameraPos[i];
		}
		const uint32_t slot = prepareView(view, sides, sides, params);
		if (!view.sets[slot]) {
			view.sets[slot] = rhi->allocateDescriptorSet(mGlassLayout);
		}

		// The bones: a skinned glass copy is judged by its pose, as the cull judges it (sfeCopyWorldBox).
		const auto bones = renderSystem->bonesBuffer() ? renderSystem->bonesBuffer() : mEmptyBuffer;
		const std::array<uint32_t, 12> ids = { transforms.id, mMeshes.id, data.instances.id, view.keys.id, view.visible.id, view.commands.id, view.params[slot].id, 1, bones.id, 0, 0, 0 };
		if (ids != view.boundIds[slot]) {
			view.boundIds[slot] = ids;
			const auto set = view.sets[slot];
			rhi->updateDescriptorSets({
				{ .set = set, .binding = 1, .buffers{ { transforms } } },
				{ .set = set, .binding = 2, .buffers{ { bones } } },
				{ .set = set, .binding = 26, .buffers{ { mMeshes } } },
				{ .set = set, .binding = 27, .buffers{ { data.instances } } },
				{ .set = set, .binding = 29, .buffers{ { view.visible } } },
				{ .set = set, .binding = 30, .buffers{ { view.commands } } },
				{ .set = set, .binding = 31, .buffers{ { view.params[slot] } } },
				{ .set = set, .binding = 32, .buffers{ { view.keys } } },
			});
		}

		SfeGlassStep step{};
		step.count = count;
		for (int i = 0; i < 3; ++i) {
			step.forward[i] = viewDir[i];
		}
		step.base = base;
		step.paddedCount = padded;

		rhi->cmdBindPipeline(cmd, mGlassPipeline);
		rhi->cmdBindDescriptorSets(cmd, mGlassPipeline, 0, &view.sets[slot], 1);
		const auto dispatch = [&](const uint32_t invocations) {
			rhi->cmdPushConstants(cmd, mGlassPipeline, ShaderStage::Compute, &step, sizeof(step));
			rhi->cmdDispatch(cmd, (invocations + kGlassLocalSize - 1) / kGlassLocalSize, 1, 1);
			// Each stage reads what the previous one wrote.
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead });
		};

		dispatch(padded);
		step.stage = 1;
		for (step.k = 2; step.k <= padded; step.k <<= 1) {
			for (step.j = step.k >> 1; step.j > 0; step.j >>= 1) {
				dispatch(padded);
			}
		}
		step.stage = 2;
		dispatch(sides);

		rhi->cmdPipelineBarrier(cmd, {
			PipelineStage::Compute,
			PipelineStage::DrawIndirect | PipelineStage::VertexShader,
			AccessMask::ShaderWrite,
			AccessMask::IndirectCommandRead | AccessMask::ShaderRead,
		});
		return true;
	}

	std::pair<uint32_t, uint32_t> GpuScene::transparentRange(const uint32_t group) const {
		const auto& data = mLists[static_cast<size_t>(List::Transparent)];
		if (group >= data.groups.size() || data.groups[group].batchCount == 0) {
			return { 0, 0 };
		}
		const auto& batch = data.batchMirror[data.groups[group].firstBatch];
		return { batch.firstInstance, batch.instanceCount };
	}

	void GpuScene::drawSorted(const CommandListHandle cmd, const View& view, const uint32_t group) const {
		const auto count = transparentRange(group).second;
		if (count == 0) {
			return;
		}
		Engine::instance()->rhi()->cmdDrawIndexedIndirect(cmd, view.commands, 0, count * 2, kCommandStride);
	}

	void GpuScene::draw(const CommandListHandle cmd, const View& view, const DrawGroup& group, const bool secondPhase) const {
		if (group.batchCount == 0) {
			return;
		}
		const auto first = group.firstBatch + (secondPhase ? view.secondPhaseOffset : 0u);
		const auto& groups = mLists[static_cast<size_t>(view.list)].groups;
		const auto index = static_cast<size_t>(&group - groups.data());
		if (view.counts && index < groups.size()) {
			Engine::instance()->rhi()->cmdDrawIndexedIndirectCount(cmd, view.commands, first * kCommandStride, view.counts,
				(index + (secondPhase ? groups.size() : 0)) * sizeof(uint32_t), group.batchCount, kCommandStride);
		}
		else {
			Engine::instance()->rhi()->cmdDrawIndexedIndirect(cmd, view.commands, first * kCommandStride, group.batchCount, kCommandStride);
		}
	}

	void GpuScene::drawVoxels(const CommandListHandle cmd, const View& view, const PipelineHandle pipeline) const {
		mCopies->drawVoxels(cmd, view.tree, pipeline);
	}

	void GpuScene::drawVoxels(const CommandListHandle cmd, const View& view, const PipelineHandle pipeline, const bool worded) const {
		mCopies->drawVoxels(cmd, view.tree, pipeline, worded ? SceneCopies::kWithWords : SceneCopies::kWithoutWords);
	}

	DescriptorSetLayoutHandle GpuScene::voxelLayout() const {
		return mCopies->voxelLayout();
	}

	PipelineHandle GpuScene::voxelPipeline(GraphicsPipelineDesc desc, const DescriptorSetLayoutHandle passSet, const std::string_view variant) const {
		return treePipeline(std::move(desc), passSet, variant, "shaders/voxel");
	}

	PipelineHandle GpuScene::impostorPipeline(GraphicsPipelineDesc desc, const DescriptorSetLayoutHandle passSet, const std::string_view variant) const {
		return treePipeline(std::move(desc), passSet, variant, "shaders/impostor");
	}

	PipelineHandle GpuScene::treePipeline(GraphicsPipelineDesc desc, const DescriptorSetLayoutHandle passSet, const std::string_view variant,
		const std::string& shaders) const {
		auto* rhi = Engine::instance()->rhi();
		const auto sets = voxelLayout();
		if (!passSet || !sets) {
			return {};
		}
		desc.layout = {};
		desc.topology = PrimitiveTopology::Triangles;
		// Only the faces towards the eye are made (voxel.vs), and a card faces it (impostor.vs), wound whichever way.
		desc.cullMode = CullMode::None;
		desc.shaders = {};
		desc.descriptorSetLayouts = { passSet, sets };
		UserFrameSet::instance().extend(desc);
		const auto named = [&](const std::string& shader) { return variant.empty() ? shader : withDefine(shader, variant); };
		desc.shaders.vertex = mCopies->shader(ShaderStage::Vertex, named(shaders + ".vs"));
		desc.shaders.fragment = mCopies->shader(ShaderStage::Fragment, named(shaders + ".fs"));
		if (!desc.shaders.vertex || !desc.shaders.fragment) {
			return {};
		}
		return rhi->createGraphicsPipeline(desc);
	}

	void GpuScene::drawImpostors(const CommandListHandle cmd, const View& view, const PipelineHandle pipeline) const {
		mCopies->drawImpostors(cmd, view.tree, pipeline);
	}

	void GpuScene::drawImpostors(const CommandListHandle cmd, const View& view, const PipelineHandle pipeline, const bool worded) const {
		mCopies->drawImpostors(cmd, view.tree, pipeline, worded ? SceneCopies::kWithWords : SceneCopies::kWithoutWords);
	}

	void GpuScene::bakeImpostors(const CommandListHandle cmd) {
		mCopies->bakeImpostors(cmd);
	}

	void GpuScene::endFrame(const CommandListHandle cmd) {
		if (mCopies) {
			mCopies->endFrame(cmd);
		}
	}

	void GpuScene::measureNeed(const CommandListHandle cmd, const View& seen, const Math::Vec3& eye, const float pixelsPerMetre,
		const float lead, const float nearest, const uint32_t materials, const uint32_t meshes) {
		auto* rhi = Engine::instance()->rhi();
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		const auto transforms = renderSystem ? renderSystem->transformsBuffer() : BufferHandle{};
		// The bones: a skinned copy asks for what its pose shows, as the cull judges it (sfeCopyWorldBox).
		const auto bones = renderSystem && renderSystem->bonesBuffer() ? renderSystem->bonesBuffer() : mEmptyBuffer;
		if (!mNeedPipeline || !mMeshes || !transforms) {
			// Asked for and not to be made: nothing will come of it to wait for.
			if (materials > 0) {
				AssetsModule::TextureStreaming::unmeasured(Pending::drawn());
			}
			if (meshes > 0) {
				MeshStreaming::unmeasured(Pending::drawn());
			}
			return;
		}
		if (mNeedSlots.size() != frameSlots()) {
			mNeedSlots.resize(frameSlots());
		}
		auto& slot = mNeedSlots[rhi->frameInFlight() % mNeedSlots.size()];
		// What this slot measured a turn ago, done with now that the slot comes round again.
		if (slot.words > 0) {
			SFE_PROFILE_ZONE("Scene need read back");
			if (const auto* words = static_cast<const uint32_t*>(rhi->mapBuffer(slot.need, MapMode::Read))) {
				if (slot.materialWords > 0) {
					SFE_PROFILE_ZONE("Scene need textures");
					AssetsModule::TextureStreaming::measured(words, slot.materialWords, slot.frame);
				}
				if (slot.meshWords > 0) {
					SFE_PROFILE_ZONE("Scene need meshes");
					MeshStreaming::measured(words + slot.meshBase, slot.meshWords, slot.frame);
				}
				SFE_PROFILE_ZONE("Scene need unmap");
				rhi->unmapBuffer(slot.need);
			}
			else {
				// Measured where nothing reads back (no device): nothing will come of it to wait for.
				if (slot.materialWords > 0) {
					AssetsModule::TextureStreaming::unmeasured(slot.frame);
				}
				if (slot.meshWords > 0) {
					MeshStreaming::unmeasured(slot.frame);
				}
			}
			slot.words = 0;
		}
		// Four words a material, then two a mesh id (gpu_need.cs): all its copies', then its seen ones'.
		const uint32_t materialWords = materials * 4u;
		const uint32_t meshWords = meshes * 2u;
		const uint32_t words = materialWords + meshWords;
		if (words == 0) {
			return;
		}
		if (!slot.need || slot.capacity < words) {
			retire(slot.work);
			retire(slot.need);
			slot.capacity = words + words / 2;
			// Measured where the GPU's atomics are fast, then copied where the CPU reads fast.
			slot.work = createBuffer(slot.capacity * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "GpuScene need measured", kSceneFrom);
			slot.need = createBuffer(slot.capacity * sizeof(uint32_t), BufferUsage::None, CpuAccess::Read, nullptr, "GpuScene need", kSceneFrom);
		}
		// The camera's pixels the levels are picked by, and a caster's as many of them as the shadow views' own pixels make
		// it (prepareView): whichever of the two asks the finer level.
		SfeCullView lod{};
		fillLodOrigin(lod);
		const float shadowScale = (std::max)(lod.lodPixels / (std::max)(kShadowLodPixels, 0.01f),
			lod.lodLostPixels / (std::max)(kShadowLodLostPixels, 0.01f));
		const auto reach = mReachBuffer ? mReachBuffer : mEmptyBuffer;
		// The textures by what the camera draws, the levels by that and the casters.
		struct Measured {
			List list;
			bool textures;
		};
		constexpr std::array<Measured, 3> kMeasured = { { { List::GBuffer, true }, { List::Transparent, true }, { List::Shadow, false } } };
		SfeNeedStep step{};
		step.eye[0] = eye.x;
		step.eye[1] = eye.y;
		step.eye[2] = eye.z;
		step.eye[3] = pixelsPerMetre;
		step.words = words;
		step.nearest = nearest;
		step.lead = lead;
		step.meshBase = materialWords;
		step.meshWords = meshWords;
		step.pixelsPerUnit = lod.lodOrigin[3];
		rhi->cmdBindPipeline(cmd, mNeedPipeline);
		for (size_t i = 0; i < kMeasured.size(); ++i) {
			const auto [list, textures] = kMeasured[i];
			const auto& data = mLists[static_cast<size_t>(list)];
			if (!slot.sets[i]) {
				slot.sets[i] = rhi->allocateDescriptorSet(mNeedLayout);
			}
			const auto instances = data.instances ? data.instances : mEmptyBuffer;
			const auto batches = data.batches ? data.batches : mEmptyBuffer;
			// The G-buffer's copies seen as its last frame's cull left them; glass, culled with no occlusion, all seen; a
			// caster's, by its shadows alone, none.
			const bool known = list == List::GBuffer && seen.list == List::GBuffer && seen.lastVisible;
			const auto last = known ? seen.lastVisible : mEmptyBuffer;
			const std::array<uint32_t, 8> ids = { transforms.id, mMeshes.id, instances.id, batches.id, reach.id, slot.work.id, last.id, bones.id };
			if (ids != slot.boundIds[i]) {
				slot.boundIds[i] = ids;
				rhi->updateDescriptorSets({
					{ .set = slot.sets[i], .binding = 1, .buffers{ { transforms } } },
					{ .set = slot.sets[i], .binding = 2, .buffers{ { bones } } },
					{ .set = slot.sets[i], .binding = 26, .buffers{ { mMeshes } } },
					{ .set = slot.sets[i], .binding = 27, .buffers{ { instances } } },
					{ .set = slot.sets[i], .binding = 28, .buffers{ { batches } } },
					{ .set = slot.sets[i], .binding = 34, .buffers{ { reach } } },
					{ .set = slot.sets[i], .binding = 40, .buffers{ { slot.work } } },
					{ .set = slot.sets[i], .binding = 41, .buffers{ { last } } },
				});
			}
			rhi->cmdBindDescriptorSets(cmd, mNeedPipeline, 0, &slot.sets[i], 1);
			// Emptied first, by the first list's set: every set holds the same buffer.
			if (i == 0) {
				step.pass = 0;
				rhi->cmdPushConstants(cmd, mNeedPipeline, ShaderStage::Compute, &step, sizeof(step));
				rhi->cmdDispatch(cmd, (words + kNeedLocalSize - 1) / kNeedLocalSize, 1, 1);
				rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
			}
			const uint32_t listMaterials = textures ? materialWords : 0u;
			if (data.batchCount == 0 || (listMaterials == 0 && meshWords == 0)) {
				continue;
			}
			step.pass = 1;
			step.batchCount = data.batchCount;
			step.seenKnown = list == List::Shadow ? 2u : known ? 1u : 0u;
			step.materialWords = listMaterials;
			step.levelScale = list == List::Shadow ? shadowScale : list == List::Transparent ? -1.f : 1.f;
			// The G-buffer's copy the dense patch is drawn over, within its square, at its full level (prepareView).
			step.patchHost = ecss::INVALID_ID;
			std::fill(std::begin(step.patchSquare), std::end(step.patchSquare), 0.f);
			if (list == List::GBuffer) {
				const auto& patch = terrainPatch();
				step.patchHost = patch.host;
				step.patchSquare[0] = patch.square.x;
				step.patchSquare[1] = patch.square.y;
				step.patchSquare[2] = patch.square.z;
			}
			rhi->cmdPushConstants(cmd, mNeedPipeline, ShaderStage::Compute, &step, sizeof(step));
			rhi->cmdDispatch(cmd, (data.batchCount + kNeedLocalSize - 1) / kNeedLocalSize, 1, 1);
			rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite, AccessMask::ShaderRead | AccessMask::ShaderWrite });
		}
		// The copies in the scene's tree, seen as the G-buffer's walk left them.
		SceneCopies::NeedInputs tree;
		tree.transforms = transforms;
		tree.meshes = mMeshes;
		tree.need = slot.work;
		tree.words = materialWords;
		tree.meshBase = materialWords;
		tree.meshWords = meshWords;
		tree.pixelsPerUnit = lod.lodOrigin[3];
		tree.shadowScale = shadowScale;
		tree.eye = eye;
		tree.pixelsPerMetre = pixelsPerMetre;
		tree.nearest = nearest;
		tree.lead = lead;
		// As the G-buffer's walk tells a copy shown as its voxels (in.threshold there), of a perspective camera's alone.
		const auto& render = renderSystem->getRenderData();
		const auto& projection = render.current.projection;
		if (projection[3][3] == 0.f && projection[0][0] > 0.f && projection[1][1] > 0.f) {
			const float tanX = 1.f / projection[0][0];
			const float tanY = 1.f / projection[1][1];
			tree.cornerCos = 1.f / std::sqrt(1.f + tanX * tanX + tanY * tanY);
			tree.nearPlane = render.cameraProjection.getNear();
			tree.voxelThreshold = kVoxelPixels * MeshStreaming::pressure() * std::exp2(static_cast<float>(seen.lodBias)) * mBudget.scale();
		}
		mCopies->measureNeed(cmd, seen.list == List::GBuffer ? seen.tree : nullptr, tree);
		// Copied for the slot's next turn to read.
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Transfer, AccessMask::ShaderWrite, AccessMask::TransferRead });
		rhi->cmdCopyBuffer(cmd, slot.work, slot.need, 0, 0, size_t{ words } * sizeof(uint32_t));
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Host, AccessMask::TransferWrite, AccessMask::HostRead });
		slot.words = words;
		slot.materialWords = materialWords;
		slot.meshBase = materialWords;
		slot.meshWords = meshWords;
		slot.frame = Pending::drawn();
	}

}
