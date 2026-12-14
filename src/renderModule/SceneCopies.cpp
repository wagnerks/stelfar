#include "SceneCopies.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <type_traits>

#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "renderModule/ImpostorRule.h"
#include "renderModule/UserFrameSet.h"

namespace SFE::Render {
	namespace {
		constexpr uint32_t kLocalSize = 64;

		// sfe_scene_walk.glsl's TreeWalk, std430.
		struct WalkParams {
			float eye[4]{};
			float forward[4]{};
			float camera[4]{};
			uint32_t perspective = 1;
			float threshold = 1.f;
			uint32_t viewMask = 0;
			uint32_t nodeCount = 0;
			float finestEdge = 0.f;
			float cellVoxels = 1.f;
			uint32_t voxels = 0;
			uint32_t binCount = 0;
			uint32_t region = 0;
			uint32_t regionCapacity = 0;
			uint32_t pendingCapacity = 0;
			uint32_t itemCapacity = 0;
			uint32_t brickCapacity = 0;
			uint32_t feedbackCapacity = 0;
			uint32_t nearBins = 0;
			uint32_t show = 0;
			uint32_t impostors = 0;
			uint32_t shapeCount = 0;
			uint32_t impostorCapacity = 0;
			float copyPixels = 3.0e38f;
			uint32_t brickWordedCapacity = 0;
			uint32_t impostorWordedCapacity = 0;
			float sharp = 1.f;
			uint32_t pad = 0;
		};
		static_assert(sizeof(WalkParams) == 144);

		// sfe_scene_walk.glsl's TreeCounters: the lists' counts, then the dispatches' and the draw's arguments.
		struct Counters {
			uint32_t pending = 0;
			uint32_t voxelItems = 0;
			uint32_t bricks = 0;
			uint32_t copies = 0;
			uint32_t impostors = 0;
			uint32_t bricksWorded = 0;
			uint32_t impostorsWorded = 0;
		};
		constexpr size_t kCountersSize = 140;
		constexpr size_t kCopiesArgs = 28;
		constexpr size_t kScatterArgs = 44;
		constexpr size_t kBricksArgs = 60;
		constexpr size_t kDrawArgs = 76;
		constexpr size_t kImpostorArgs = 92;
		constexpr size_t kDrawWordedArgs = 108;
		constexpr size_t kImpostorWordedArgs = 124;
		static_assert(sizeof(Counters) == kCopiesArgs);

		// scene_need.cs's SceneNeedStep.
		struct NeedStep {
			float eye[4]{};
			uint32_t itemCount = 0;
			uint32_t words = 0;
			float nearest = 0.f;
			float lead = 0.f;
			uint32_t seenKnown = 0;
			uint32_t meshBase = 0;
			uint32_t meshWords = 0;
			float pixelsPerUnit = 0.f;
			float voxelThreshold = 0.f;
			float nearPlane = 0.f;
			float cornerCos = 0.f;
			float shadowScale = 0.f;
		};
		static_assert(sizeof(NeedStep) == 64);
		// What it reads, then the rest of the tree's (sfe_scene_tree.glsl declares them all), then what it writes.
		constexpr std::array<uint32_t, 20> kNeedBindings = { 1, 26, 41, 43, 44, 45, 60, 42, 47, 48, 49, 50, 54, 59, 62, 63, 64, 66, 67, 65 };

		// TreeStep, the passes' push constants.
		struct Step {
			uint32_t mode = 0;
			uint32_t first = 0;
			uint32_t capacity = 0;
			uint32_t pad = 0;
		};
		// The feedback's words before its entries.
		constexpr size_t kFeedbackHead = 4;

		// What a view's lists start as, before its walks ask for more.
		constexpr uint32_t kFirstPending = 1u << 15;
		constexpr uint32_t kFirstItems = 1u << 12;
		constexpr uint32_t kFirstBricks = 1u << 16;
		constexpr uint32_t kFirstRegion = 1u << 15;
		constexpr uint32_t kFirstImpostors = 1u << 12;
		// Those of copies with words of their own (their lists' second parts): few, litter and such.
		constexpr uint32_t kFirstWordedBricks = 1u << 12;
		constexpr uint32_t kFirstWordedImpostors = 1u << 8;

		// The walk's bindings (sfe_scene_walk.glsl, sfe_scene_tree.glsl), and the voxels' and the impostors' draws' (their
		// set 1): its buffers, then the impostors' three pictures.
		constexpr std::array<uint32_t, 31> kWalkBindings = { 1, 26, 31, 33, 40, 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56, 57,
			58, 59, 60, 61, 62, 63, 64, 66, 67 };
		constexpr std::array<uint32_t, 15> kDrawBindings = { 42, 43, 44, 45, 47, 48, 49, 50, 54, 59, 62, 63, 64, 66, 67 };
		constexpr std::array<uint32_t, 3> kDrawImages = { 70, 71, 72 };

		bool& kVoxelsDrawn = Params::value("Geometry", "voxelsDrawn", true, { .help = "Whether the scene's copies are drawn as "
			"their voxels and their cells' where those show within the error (Geometry/voxelPixels): off, every copy by its "
			"triangles, to compare. Needs the models' voxels (Geometry/voxels)." });
		int& kCellsBuilding = Params::value("Geometry", "cellsBuilding", 8, { .help = "The most cells' aggregates made on the "
			"workers at once, the nearest wanted first.", .min = 1, .max = 64 });
		bool& kShowVoxels = Params::value("Geometry", "showVoxels", false, { .help = "The scene's voxels drawn in flat colours "
			"by what they are, lit as the rest: a copy's own blue, a cell's orange, every other level darker; the copies drawn "
			"by their triangles as they are. What the scene's tree draws as what, at a look." });
		bool& kImpostorsDrawn = Params::value("Geometry", "impostors", true, { .help = "Whether the scene's copies are drawn as "
			"their shapes' impostors where those show within the error (Geometry/voxelPixels): pictures of the shape from 64 "
			"ways round it, made on the GPU as its copies are first wanted so (Geometry/impostorLayers, impostorBakes). Off: "
			"as their voxels or their triangles. Only with Geometry/voxelsDrawn." });
		float& kCopyPixels = Params::value("Geometry", "copyPixels", 6.f, { .help = "The most pixels the largest copy under a "
			"cell may show as (its radius) for the cell's aggregate to stand in for its copies: larger, each drawn by itself, "
			"as its impostor or its voxels -- a cell's aggregate costs more to draw than its copies' impostors, while they "
			"show.", .min = 0.5f, .max = 64.f });
		bool& kTreeCheck = Params::value("Geometry", "treeCheck", false, { .help = "The next walk of a view without occlusion "
			"(a shadow cascade) read back and compared with the CPU's walk of the same view, the differences logged; then off." });

		RenderHardwareInterface* device() {
			return Engine::instance()->rhi();
		}

		uint32_t frameSlots() {
			return (std::max)(1u, device()->framesInFlight());
		}

		void retire(BufferHandle& buffer) {
			if (buffer) {
				device()->destroyBuffer(buffer);
				buffer = {};
			}
		}

		BufferHandle makeBuffer(const size_t size, const BufferUsage usage, const CpuAccess access, const void* data, const char* name) {
			BufferDesc desc;
			desc.size = (std::max)(size, size_t{ 16 });
			desc.usage = usage;
			desc.cpuAccess = access;
			desc.debugName = name;
			return device()->createBuffer(desc, data);
		}

		// Room for `needed`, a power of two no less than `least`.
		size_t roomFor(const size_t needed, const size_t least) {
			size_t room = (std::max)(least, size_t{ 16 });
			while (room < needed) {
				room *= 2;
			}
			return room;
		}

		// A buffer of `count` elements of `stride` bytes put on the device: made anew, larger, when it has no room, and then
		// sent whole; else only the runs `dirty` names. Whether it was made anew.
		bool sendRuns(BufferHandle& buffer, size_t& capacity, const void* data, const size_t count, const size_t stride,
			const std::vector<std::pair<uint32_t, uint32_t>>& dirty, bool all, const char* name) {
			bool made = false;
			if (!buffer || count > capacity) {
				retire(buffer);
				capacity = roomFor(count + count / 4, 64);
				buffer = makeBuffer(capacity * stride, BufferUsage::Storage, CpuAccess::None, nullptr, name);
				made = true;
				all = true;
			}
			const auto* bytes = static_cast<const uint8_t*>(data);
			if (all) {
				if (count > 0) {
					device()->updateBuffer(buffer, 0, count * stride, bytes);
				}
				return made;
			}
			for (const auto& [first, last] : dirty) {
				const size_t end = (std::min)(static_cast<size_t>(last), count);
				if (first < end) {
					device()->updateBuffer(buffer, first * stride, (end - first) * stride, bytes + first * stride);
				}
			}
			return made;
		}

		// Runs merged: sorted, touching ones joined.
		void addRun(std::vector<std::pair<uint32_t, uint32_t>>& runs, const uint32_t first, const uint32_t last) {
			if (first < last) {
				runs.emplace_back(first, last);
			}
		}
		std::vector<std::pair<uint32_t, uint32_t>> merged(std::vector<std::pair<uint32_t, uint32_t>> runs) {
			std::sort(runs.begin(), runs.end());
			std::vector<std::pair<uint32_t, uint32_t>> out;
			for (const auto& run : runs) {
				if (!out.empty() && run.first <= out.back().second) {
					out.back().second = (std::max)(out.back().second, run.second);
				}
				else {
					out.push_back(run);
				}
			}
			return out;
		}

		const PipelineBarrier kComputeToCompute{ PipelineStage::Compute, PipelineStage::Compute, AccessMask::ShaderWrite,
			AccessMask::ShaderRead | AccessMask::ShaderWrite };
		const PipelineBarrier kComputeToIndirect{ PipelineStage::Compute, PipelineStage::DrawIndirect | PipelineStage::Compute,
			AccessMask::ShaderWrite, AccessMask::IndirectCommandRead | AccessMask::ShaderRead | AccessMask::ShaderWrite };
	}

	struct SceneCopiesView {
		BufferHandle counters;
		BufferHandle reached;
		size_t reachedCapacity = 0;
		BufferHandle items;
		uint32_t itemCapacity = kFirstItems;
		size_t itemsMade = 0;
		BufferHandle pending;
		uint32_t pendingCapacity = kFirstPending;
		size_t pendingMade = 0;
		BufferHandle binCounts;
		size_t binCapacity = 0;
		BufferHandle bricks;
		uint32_t brickCapacity = kFirstBricks;
		uint32_t brickWordedCapacity = kFirstWordedBricks;
		size_t bricksMade = 0;
		uint32_t regionCapacity = kFirstRegion;
		BufferHandle impostorItems;
		uint32_t impostorCapacity = kFirstImpostors;
		uint32_t impostorWordedCapacity = kFirstWordedImpostors;
		size_t impostorsMade = 0;
		BufferHandle lastSeen;
		size_t lastSeenCapacity = 0;
		// By slot (GpuScene's: frame slot and phase): the walk's numbers, its counters read back as it left them, its sets.
		std::vector<BufferHandle> walks;
		std::vector<BufferHandle> countsBack;
		std::vector<uint8_t> countsWritten;
		std::vector<DescriptorSetHandle> walkSets;
		std::vector<std::vector<uint32_t>> walkIds;
		std::vector<DescriptorSetHandle> drawSets;
		std::vector<std::vector<uint32_t>> drawIds;
		// The slot whose set the last walk listing voxels wrote; none before one.
		uint32_t drawSlot = UINT32_MAX;

		void slots(const size_t count) {
			if (walks.size() < count) {
				walks.resize(count);
				countsBack.resize(count);
				countsWritten.resize(count, 0);
				walkSets.resize(count);
				walkIds.resize(count);
				drawSets.resize(count);
				drawIds.resize(count);
			}
		}

		~SceneCopiesView() {
			// None once the engine has gone: its RHI took them with it.
			auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
			if (!rhi) {
				return;
			}
			for (const auto buffer : { counters, reached, items, pending, binCounts, bricks, impostorItems, lastSeen }) {
				if (buffer) {
					rhi->destroyBuffer(buffer);
				}
			}
			for (const auto* list : { &walks, &countsBack }) {
				for (const auto buffer : *list) {
					if (buffer) {
						rhi->destroyBuffer(buffer);
					}
				}
			}
			for (const auto* list : { &walkSets, &drawSets }) {
				for (const auto set : *list) {
					if (set) {
						rhi->freeDescriptorSet(set);
					}
				}
			}
		}
	};

	// A walk's results read back and compared with the CPU's walk of the same view, as it stood when the walk was recorded.
	struct SceneCopies::Check {
		uint64_t upload = 0;
		uint32_t frameSlot = 0;
		BufferHandle copy;  // the counters, then the voxel items, then the copies' parts
		uint32_t itemCapacity = 0;
		uint32_t pendingCapacity = 0;
		std::vector<uint32_t> cells;
		std::vector<std::pair<uint32_t, uint32_t>> voxelCopies; // object, its level's record
		std::vector<uint32_t> triangleCopies;
		std::vector<uint32_t> impostorCopies;
		uint32_t impostorCapacity = 0;
		uint32_t impostorWordedCapacity = 0;
		// Why the CPU's walk drew a copy otherwise than as its impostor: its shape has none (too few triangles, not bound,
		// none made at all), none fine enough is made yet, even its finest would still show; and by how far each way was drawn,
		// by its nearest point: under 50, 100, 200, 400 m and further.
		size_t noImpostor = 0;
		size_t notMade = 0;
		size_t wouldShow = 0;
		std::set<uint32_t> shapesNotMade;
		std::array<std::array<size_t, 5>, 3> farByWay{}; // impostors, voxels, triangles
		size_t wanted = 0;
		std::string view;
		std::string about; // the tree and the view as the walk took them
		bool countsOnly = false;
		uint32_t brickCapacity = 0;
		// The bins' counts, their commands and the region's instances, as the walk left them.
		BufferHandle draws;
		std::vector<BinRecord> bins;
		uint32_t region = 0;
		uint32_t regionCapacity = 0;
	};

	size_t SceneCopies::Pool::take(const size_t count) {
		for (size_t i = 0; i < free.size(); ++i) {
			if (free[i].second >= count) {
				const size_t first = free[i].first;
				free[i].first += count;
				free[i].second -= count;
				if (free[i].second == 0) {
					free.erase(free.begin() + static_cast<std::ptrdiff_t>(i));
				}
				return first;
			}
		}
		const size_t first = end;
		end += count;
		return first;
	}

	void SceneCopies::Pool::give(const size_t first, const size_t count) {
		if (count == 0) {
			return;
		}
		auto at = static_cast<size_t>(std::lower_bound(free.begin(), free.end(), std::make_pair(first, size_t{ 0 })) - free.begin());
		free.insert(free.begin() + static_cast<std::ptrdiff_t>(at), { first, count });
		if (at + 1 < free.size() && free[at].first + free[at].second == free[at + 1].first) {
			free[at].second += free[at + 1].second;
			free.erase(free.begin() + static_cast<std::ptrdiff_t>(at) + 1);
		}
		if (at > 0 && free[at - 1].first + free[at - 1].second == free[at].first) {
			free[at - 1].second += free[at].second;
			free.erase(free.begin() + static_cast<std::ptrdiff_t>(at));
			--at;
		}
		// What reaches the end gives the end back.
		if (free[at].first + free[at].second == end) {
			end = free[at].first;
			free.erase(free.begin() + static_cast<std::ptrdiff_t>(at));
		}
	}

	SceneCopies::SceneCopies() : mAggregates(mTree), mImpostors(std::make_unique<SceneImpostors>()) {
		mCellBricks.stride = sizeof(VoxelBrick);
		mCellVoxels.stride = sizeof(Voxel);
		mCellSources.stride = sizeof(uint32_t);
	}

	SceneCopies::~SceneCopies() {
		auto* rhi = Singleton<Engine>::isAlive() ? Engine::instance()->rhi() : nullptr;
		if (!rhi) {
			return;
		}
		std::vector<BufferHandle> buffers = { mNodes, mItems, mCells, mCellBricks.buffer, mCellVoxels.buffer, mCellSources.buffer, mShapeOfBuffer,
			mShapeBuffer, mPartBuffer, mModelBuffer, mLevelBuffer, mModelBrickBuffer, mModelVoxelBuffer, mEmpty };
		buffers.insert(buffers.end(), mBinBuffers.begin(), mBinBuffers.end());
		for (const auto& feedback : mFeedback) {
			buffers.push_back(feedback.work);
			buffers.push_back(feedback.buffer);
		}
		for (const auto& check : mChecks) {
			buffers.push_back(check->copy);
			buffers.push_back(check->draws);
		}
		for (const auto buffer : buffers) {
			if (buffer) {
				rhi->destroyBuffer(buffer);
			}
		}
		for (const auto set : mNeedSets) {
			if (set) {
				rhi->freeDescriptorSet(set);
			}
		}
		for (const auto pipeline : { mNeedPipeline, mClearPipeline, mNodesPipeline, mArgsPipeline, mCopiesPipeline, mBinsPipeline, mScatterPipeline,
				 mBricksPipeline }) {
			if (pipeline) {
				rhi->destroyGraphicsPipeline(pipeline);
			}
		}
		for (const auto layout : { mWalkLayout, mDrawLayout, mNeedLayout }) {
			if (layout) {
				rhi->destroyDescriptorSetLayout(layout);
			}
		}
		for (const auto& [path, module] : mShaders) {
			if (module) {
				rhi->destroyShaderModule(module);
			}
		}
	}

	ShaderModuleHandle SceneCopies::shader(const ShaderStage stage, const std::string& path) {
		auto& module = mShaders[path];
		if (!module) {
			module = device()->loadShader(stage, path);
		}
		return module;
	}

	void SceneCopies::init() {
		auto* rhi = device();
		DescriptorSetLayoutDesc walk;
		for (const uint32_t binding : kWalkBindings) {
			walk.bindings.push_back({ binding, DescriptorType::StorageBuffer, ShaderStage::Compute });
		}
		mWalkLayout = rhi->createDescriptorSetLayout(walk);
		DescriptorSetLayoutDesc draw;
		for (const uint32_t binding : kDrawBindings) {
			draw.bindings.push_back({ binding, DescriptorType::StorageBuffer, ShaderStage::Vertex | ShaderStage::Fragment });
		}
		for (const uint32_t binding : kDrawImages) {
			draw.bindings.push_back({ binding, DescriptorType::CombinedImageSampler, ShaderStage::Fragment });
		}
		mDrawLayout = rhi->createDescriptorSetLayout(draw);
		const auto pipeline = [&](const char* path) {
			ComputePipelineDesc desc;
			desc.compute = shader(ShaderStage::Compute, path);
			desc.descriptorSetLayouts = { mWalkLayout };
			desc.pushConstantSize = sizeof(Step);
			return rhi->createComputePipeline(desc);
		};
		mClearPipeline = pipeline("shaders/scene_clear.cs");
		mNodesPipeline = pipeline("shaders/scene_nodes.cs");
		mArgsPipeline = pipeline("shaders/scene_args.cs");
		mCopiesPipeline = pipeline("shaders/scene_copies.cs");
		mBinsPipeline = pipeline("shaders/scene_bins.cs");
		mScatterPipeline = pipeline("shaders/scene_scatter.cs");
		mBricksPipeline = pipeline("shaders/scene_bricks.cs");
		DescriptorSetLayoutDesc need;
		for (const uint32_t binding : kNeedBindings) {
			need.bindings.push_back({ binding, DescriptorType::StorageBuffer, ShaderStage::Compute });
		}
		mNeedLayout = rhi->createDescriptorSetLayout(need);
		ComputePipelineDesc needDesc;
		needDesc.compute = shader(ShaderStage::Compute, "shaders/scene_need.cs");
		needDesc.descriptorSetLayouts = { mNeedLayout };
		needDesc.pushConstantSize = sizeof(NeedStep);
		mNeedPipeline = rhi->createComputePipeline(needDesc);
		mEmpty = makeBuffer(16, BufferUsage::Storage, CpuAccess::None, nullptr, "Scene copies empty");
		mImpostors->init();
	}

	RenderHardwareInterface::PipelineMade SceneCopies::made(const char** notMade) const {
		return device()->pipelinesMade({ { "shaders/scene_clear.cs", mClearPipeline }, { "shaders/scene_nodes.cs", mNodesPipeline },
			{ "shaders/scene_args.cs", mArgsPipeline }, { "shaders/scene_copies.cs", mCopiesPipeline }, { "shaders/scene_bins.cs", mBinsPipeline },
			{ "shaders/scene_scatter.cs", mScatterPipeline }, { "shaders/scene_bricks.cs", mBricksPipeline }, { "shaders/scene_need.cs", mNeedPipeline } },
			notMade);
	}

	uint32_t SceneCopies::modelOf(const std::shared_ptr<const VoxelModel>& voxels) {
		if (const auto it = mModelIndex.find(voxels.get()); it != mModelIndex.end()) {
			return it->second;
		}
		const auto index = static_cast<uint32_t>(mModelRecords.size());
		ModelPlace place;
		place.voxels = voxels;
		place.firstBrick = mModelBricks;
		place.firstVoxel = mModelVoxels;
		mModelBricks += voxels->bricks.size();
		mModelVoxels += voxels->voxels.size();
		ModelRecord record;
		record.firstLevel = static_cast<uint32_t>(mLevelRecords.size());
		record.levelCount = static_cast<uint32_t>(voxels->levels.size());
		record.alone = voxels->alone;
		for (const auto& level : voxels->levels) {
			LevelRecord out;
			std::memcpy(out.origin, level.origin, sizeof(out.origin));
			out.edge = level.edge;
			out.firstBrick = static_cast<uint32_t>(place.firstBrick + level.firstBrick);
			out.brickCount = level.brickCount;
			out.firstVoxel = static_cast<uint32_t>(place.firstVoxel);
			mLevelRecords.push_back(out);
		}
		mModels.push_back(std::move(place));
		mModelRecords.push_back(record);
		mModelIndex.emplace(voxels.get(), index);
		return index;
	}

	void SceneCopies::setShape(const uint32_t shape, const std::span<const PartRecord> parts, std::shared_ptr<const VoxelModel> voxels,
		SceneImpostors::Source impostor) {
		if (shape >= mShapes.size()) {
			mShapes.resize(shape + 1);
			mShapeVoxels.resize(shape + 1);
		}
		ShapeRecord record;
		record.firstPart = static_cast<uint32_t>(mParts.size());
		record.partCount = static_cast<uint32_t>(parts.size());
		record.model = voxels && *voxels ? modelOf(voxels) : kNone;
		mParts.insert(mParts.end(), parts.begin(), parts.end());
		mShapes[shape] = record;
		mShapeVoxels[shape] = std::move(voxels);
		mShapesDirty = true;
		mImpostors->setShape(shape, std::move(impostor));
	}

	std::span<const SceneCopies::PartRecord> SceneCopies::partsOf(const uint32_t shape) const {
		if (shape >= mShapes.size() || size_t{ mShapes[shape].firstPart } + mShapes[shape].partCount > mParts.size()) {
			return {};
		}
		return std::span<const PartRecord>(mParts).subspan(mShapes[shape].firstPart, mShapes[shape].partCount);
	}

	void SceneCopies::clearShapes() {
		// Their parts' bins are the old groups': none drawn until told of again. Their voxels stay theirs.
		for (auto& shape : mShapes) {
			shape.firstPart = 0;
			shape.partCount = 0;
		}
		mParts.clear();
		mShapesDirty = true;
		mImpostors->clearShapes();
	}

	void SceneCopies::place(const std::span<const Placement> copies) {
		if (copies.empty()) {
			return;
		}
		std::vector<uint32_t> objects;
		std::vector<SceneTree::Item> items;
		std::vector<SceneAggregates::Source> sources;
		objects.reserve(copies.size());
		items.reserve(copies.size());
		sources.reserve(copies.size());
		for (const auto& copy : copies) {
			objects.push_back(copy.object);
			SceneTree::Item item;
			item.lo = copy.lo;
			item.hi = copy.hi;
			item.origin = { copy.transform[3].x, copy.transform[3].z };
			item.reach = 0.f;
			item.mask = copy.kinds;
			items.push_back(item);
			sources.push_back({ copy.shape < mShapeVoxels.size() ? mShapeVoxels[copy.shape] : nullptr, copy.transform });
			mImpostors->placed(copy.shape, copy.transform);
			if (copy.object >= mShapeOf.size()) {
				mShapeOf.resize(roomFor(size_t{ copy.object } + 1, 1024), kNone);
				mShapeOfDirty.emplace_back(0u, static_cast<uint32_t>(mShapeOf.size()));
			}
			// Its shape, with whether it has words of its own above it.
			const uint32_t word = copy.shape | (worded(copy.object) ? kWorded : 0u);
			if (mShapeOf[copy.object] != word) {
				mShapeOf[copy.object] = word;
				mShapeOfDirty.emplace_back(copy.object, copy.object + 1);
			}
		}
		mAggregates.set(objects, items, sources);
	}

	bool SceneCopies::cellWorded(const CellAggregate& aggregate) const {
		return std::any_of(aggregate.sources.begin(), aggregate.sources.end(), [this](const uint32_t object) { return worded(object); });
	}

	void SceneCopies::setWorded(const uint32_t object, const bool worded) {
		if (object >= mWorded.size()) {
			if (!worded) {
				return;
			}
			mWorded.resize(roomFor(size_t{ object } + 1, 1024), 0);
		}
		const bool was = mWorded[object] != 0;
		mWorded[object] = worded ? 1 : 0;
		// The cells over it whose voxels are its: theirs made again with the next upload.
		if (was != worded) {
			for (uint32_t node = mTree.nodeOf(object); node != kNone; node = mTree.parentOf(node)) {
				if (node < mHeld.size() && mHeld[node].aggregate) {
					mCellsReworded.push_back(node);
				}
			}
		}
		// A copy placed has its word made again; one not placed takes it when it is.
		if (object < mShapeOf.size() && mShapeOf[object] != kNone) {
			const uint32_t word = (mShapeOf[object] & ~kWorded) | (worded ? kWorded : 0u);
			if (mShapeOf[object] != word) {
				mShapeOf[object] = word;
				mShapeOfDirty.emplace_back(object, object + 1);
			}
		}
	}

	void SceneCopies::remove(const std::span<const uint32_t> objects) {
		if (objects.empty()) {
			return;
		}
		mAggregates.remove(objects);
		for (const uint32_t object : objects) {
			if (object < mShapeOf.size() && mShapeOf[object] != kNone) {
				mShapeOf[object] = kNone;
				mShapeOfDirty.emplace_back(object, object + 1);
			}
		}
	}

	void SceneCopies::setBins(const uint32_t list, std::vector<BinRecord> bins) {
		mBinCounts[list] = static_cast<uint32_t>(bins.size());
		mBins[list] = std::move(bins);
		mBinsDirty[list] = true;
	}

	void SceneCopies::update() {
		SFE_PROFILE_ZONE("Scene copies");
		// What has been made since put in; what the views told of last, the cells wanted made next; as many set to be made as
		// the workers are given at once.
		mAggregates.collect();
		if (mBack) {
			mAggregates.frame(mDrawnBack, mWantedBack);
			mCellsOn = mBackOn;
			mBack = false;
		}
		const size_t most = static_cast<size_t>((std::max)(kCellsBuilding, 1));
		const size_t busy = mAggregates.building();
		if (busy < most) {
			mAggregates.start(most - busy);
		}
		// What changed of the cells and of the tree, for the upload.
		if (mAggregates.clearedSinceTaken()) {
			mCellsCleared = true;
			mCellChanges.clear();
		}
		for (const uint32_t node : mAggregates.takeChanged()) {
			CellChange change;
			change.node = node;
			change.known = mAggregates.knownOf(node);
			if (auto held = mAggregates.heldOf(node); held && held->stands()) {
				change.aggregate = std::move(held);
			}
			mCellChanges.push_back(std::move(change));
		}
		auto dirty = mTree.takeDirty();
		mTreeDirty.nodes.insert(mTreeDirty.nodes.end(), dirty.nodes.begin(), dirty.nodes.end());
		mTreeDirty.items.insert(mTreeDirty.items.end(), dirty.items.begin(), dirty.items.end());
		mTreeDirty.roots = mTreeDirty.roots || dirty.roots;
		mImpostors->frame();
	}

	void SceneCopies::upload() {
		SFE_PROFILE_ZONE("Scene copies upload");
		++mUploads;
		auto* rhi = device();

		// The tree as it changed.
		const auto& nodes = mTree.nodes();
		const auto& items = mTree.items();
		sendRuns(mNodes, mNodeCapacity, nodes.data(), nodes.size(), sizeof(SceneTree::NodeRecord), merged(std::move(mTreeDirty.nodes)), mTreeAll,
			"Scene tree cells");
		sendRuns(mItems, mItemCapacity, items.data(), items.size(), sizeof(SceneTree::ItemRecord), merged(std::move(mTreeDirty.items)), mTreeAll,
			"Scene tree copies");
		mTreeDirty = {};
		mTreeAll = false;
		mNodeSlots = static_cast<uint32_t>(nodes.size());

		// The cells: those let go of give their pools' ranges back before those put in take theirs.
		std::vector<std::pair<uint32_t, uint32_t>> cellRuns;
		bool cellsAll = false;
		if (mCellsCleared) {
			mCellsCleared = false;
			mHeld.clear();
			for (auto* pool : { &mCellBricks, &mCellVoxels, &mCellSources }) {
				pool->free.clear();
				pool->end = 0;
			}
			mCellRecords.assign(nodes.size(), {});
			cellsAll = true;
		}
		if (mCellRecords.size() < nodes.size()) {
			addRun(cellRuns, static_cast<uint32_t>(mCellRecords.size()), static_cast<uint32_t>(nodes.size()));
			mCellRecords.resize(nodes.size());
		}
		mHeld.resize((std::max)(mHeld.size(), mCellRecords.size()));
		// A cell told of twice since the last upload stands as the last says.
		std::vector<const CellChange*> last;
		{
			std::unordered_map<uint32_t, size_t> at;
			for (size_t i = 0; i < mCellChanges.size(); ++i) {
				at[mCellChanges[i].node] = i;
			}
			for (const auto& [node, i] : at) {
				if (node < mCellRecords.size()) {
					last.push_back(&mCellChanges[i]);
				}
			}
			std::sort(last.begin(), last.end(), [](const CellChange* a, const CellChange* b) { return a->node < b->node; });
		}
		for (const auto* change : last) {
			auto& held = mHeld[change->node];
			if (held.aggregate) {
				mCellBricks.give(held.firstBrick, held.aggregate->bricks.size());
				mCellVoxels.give(held.firstVoxel, held.aggregate->voxels.size());
				mCellSources.give(held.firstSource, held.aggregate->sources.size());
				held = {};
			}
		}
		std::vector<uint32_t> taken;
		for (const auto* change : last) {
			CellRecord record;
			if (change->known.known) {
				record.flags |= 1u;
				record.error = change->known.error;
				record.kinds = change->known.kinds;
				if (change->known.stands) {
					record.flags |= 2u;
				}
			}
			if (const auto& aggregate = change->aggregate) {
				auto& held = mHeld[change->node];
				held.aggregate = aggregate;
				held.firstBrick = mCellBricks.take(aggregate->bricks.size());
				held.firstVoxel = mCellVoxels.take(aggregate->voxels.size());
				held.firstSource = mCellSources.take(aggregate->sources.size());
				record.flags |= 4u;
				record.brickCount = static_cast<uint32_t>(aggregate->bricks.size());
				record.firstBrick = static_cast<uint32_t>(held.firstBrick);
				record.firstVoxel = static_cast<uint32_t>(held.firstVoxel);
				record.firstSource = static_cast<uint32_t>(held.firstSource);
				record.edge = aggregate->edge;
				std::memcpy(record.origin, aggregate->origin, sizeof(aggregate->origin));
				record.flags |= cellWorded(*aggregate) ? 8u : 0u;
				taken.push_back(change->node);
			}
			mCellRecords[change->node] = record;
			addRun(cellRuns, change->node, change->node + 1);
		}
		mCellChanges.clear();
		// Those whose copies' words came or went.
		for (const uint32_t node : mCellsReworded) {
			if (node < mCellRecords.size() && node < mHeld.size() && mHeld[node].aggregate && (mCellRecords[node].flags & 4u) != 0) {
				const uint32_t flags = (mCellRecords[node].flags & ~8u) | (cellWorded(*mHeld[node].aggregate) ? 8u : 0u);
				if (flags != mCellRecords[node].flags) {
					mCellRecords[node].flags = flags;
					addRun(cellRuns, node, node + 1);
				}
			}
		}
		mCellsReworded.clear();
		sendRuns(mCells, mCellCapacity, mCellRecords.data(), mCellRecords.size(), sizeof(CellRecord), merged(std::move(cellRuns)), cellsAll,
			"Scene cells");
		// The pools: one made anew larger has every cell it holds put back; else only those put in now.
		const auto sendPool = [&](Pool& pool, const char* name, const auto& dataOf, const auto& firstOf) {
			bool all = false;
			if (!pool.buffer || pool.end > pool.capacity) {
				retire(pool.buffer);
				pool.capacity = roomFor(pool.end + pool.end / 4, 1024);
				pool.buffer = makeBuffer(pool.capacity * pool.stride, BufferUsage::Storage, CpuAccess::None, nullptr, name);
				all = true;
			}
			const auto send = [&](const uint32_t node) {
				const auto& held = mHeld[node];
				const auto& data = dataOf(*held.aggregate);
				if (!data.empty()) {
					rhi->updateBuffer(pool.buffer, firstOf(held) * pool.stride, data.size() * pool.stride, data.data());
				}
			};
			if (all) {
				for (uint32_t node = 0; node < mHeld.size(); ++node) {
					if (mHeld[node].aggregate) {
						send(node);
					}
				}
			}
			else {
				for (const uint32_t node : taken) {
					send(node);
				}
			}
		};
		sendPool(mCellBricks, "Scene cell bricks", [](const CellAggregate& a) -> const auto& { return a.bricks; },
			[](const Held& h) { return h.firstBrick; });
		sendPool(mCellVoxels, "Scene cell voxels", [](const CellAggregate& a) -> const auto& { return a.voxels; },
			[](const Held& h) { return h.firstVoxel; });
		sendPool(mCellSources, "Scene cell sources", [](const CellAggregate& a) -> const auto& { return a.sources; },
			[](const Held& h) { return h.firstSource; });

		// The copies' shapes.
		sendRuns(mShapeOfBuffer, mShapeOfCapacity, mShapeOf.data(), mShapeOf.size(), sizeof(uint32_t), merged(std::move(mShapeOfDirty)), false,
			"Scene copies' shapes");
		mShapeOfDirty.clear();
		if (mShapesDirty || !mShapeBuffer) {
			mShapesDirty = false;
			sendRuns(mShapeBuffer, mShapeCapacity, mShapes.data(), mShapes.size(), sizeof(ShapeRecord), {}, true, "Scene shapes");
			sendRuns(mPartBuffer, mPartCapacity, mParts.data(), mParts.size(), sizeof(PartRecord), {}, true, "Scene shape parts");
		}
		for (uint32_t list = 0; list < kLists; ++list) {
			if (mBinsDirty[list] || !mBinBuffers[list]) {
				mBinsDirty[list] = false;
				sendRuns(mBinBuffers[list], mBinCapacity[list], mBins[list].data(), mBins[list].size(), sizeof(BinRecord), {}, true, "Scene bins");
			}
		}

		// The models' voxels new since: records whole, the pools from where they were, all of them into pools made anew.
		if (mModelsUp < mModels.size() || !mModelBuffer) {
			sendRuns(mModelBuffer, mModelCapacity, mModelRecords.data(), mModelRecords.size(), sizeof(ModelRecord), {}, true, "Scene models");
			sendRuns(mLevelBuffer, mLevelCapacity, mLevelRecords.data(), mLevelRecords.size(), sizeof(LevelRecord), {}, true, "Scene model levels");
			size_t from = mModelsUp;
			if (!mModelBrickBuffer || mModelBricks > mModelBrickCapacity) {
				retire(mModelBrickBuffer);
				mModelBrickCapacity = roomFor(mModelBricks + mModelBricks / 4, 4096);
				mModelBrickBuffer = makeBuffer(mModelBrickCapacity * sizeof(VoxelBrick), BufferUsage::Storage, CpuAccess::None, nullptr, "Scene model bricks");
				from = 0;
			}
			if (!mModelVoxelBuffer || mModelVoxels > mModelVoxelCapacity) {
				retire(mModelVoxelBuffer);
				mModelVoxelCapacity = roomFor(mModelVoxels + mModelVoxels / 4, 16384);
				mModelVoxelBuffer = makeBuffer(mModelVoxelCapacity * sizeof(Voxel), BufferUsage::Storage, CpuAccess::None, nullptr, "Scene model voxels");
				from = 0;
			}
			for (size_t m = from; m < mModels.size(); ++m) {
				const auto& place = mModels[m];
				if (!place.voxels->bricks.empty()) {
					rhi->updateBuffer(mModelBrickBuffer, place.firstBrick * sizeof(VoxelBrick), place.voxels->bricks.size() * sizeof(VoxelBrick),
						place.voxels->bricks.data());
				}
				if (!place.voxels->voxels.empty()) {
					rhi->updateBuffer(mModelVoxelBuffer, place.firstVoxel * sizeof(Voxel), place.voxels->voxels.size() * sizeof(Voxel),
						place.voxels->voxels.data());
				}
			}
			mModelsUp = mModels.size();
		}
		mImpostors->upload();
	}

	size_t SceneCopies::Feedback::words() const {
		return kFeedbackHead + size_t{ capacity } * 3 + size_t{ shapes } * (1 + ImpostorRule::kSfeImpostorCounts);
	}

	void SceneCopies::endFrame(const CommandListHandle cmd) {
		auto* rhi = device();
		const uint32_t slots = frameSlots();
		if (mFeedback.size() < slots) {
			return;
		}
		auto& feedback = mFeedback[rhi->frameInFlight() % slots];
		if (!feedback.written || feedback.copied || !feedback.work || !feedback.buffer) {
			return;
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Transfer, AccessMask::ShaderWrite, AccessMask::TransferRead });
		rhi->cmdCopyBuffer(cmd, feedback.work, feedback.buffer, 0, 0, feedback.words() * sizeof(uint32_t));
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Host, AccessMask::TransferWrite, AccessMask::HostRead });
		feedback.copied = true;
	}

	void SceneCopies::readBack(const uint32_t frameSlot) {
		auto* rhi = device();
		auto& feedback = mFeedback[frameSlot];
		if (feedback.written && feedback.buffer) {
			// Nothing to read where its frame did not copy it out.
			const bool copied = feedback.copied;
			feedback.written = false;
			feedback.copied = false;
			const auto* words = copied ? static_cast<const uint32_t*>(rhi->mapBuffer(feedback.buffer, MapMode::Read)) : nullptr;
			if (words) {
				const uint32_t capacity = feedback.capacity;
				const uint32_t drawn = (std::min)(words[0], capacity);
				const uint32_t wanted = (std::min)(words[1], capacity);
				mDrawnBack.assign(words + kFeedbackHead, words + kFeedbackHead + drawn);
				mWantedBack.clear();
				const uint32_t* pairs = words + kFeedbackHead + capacity;
				for (uint32_t i = 0; i < wanted; ++i) {
					float depth = 0.f;
					std::memcpy(&depth, &pairs[2 * i + 1], sizeof(depth));
					mWantedBack.push_back({ pairs[2 * i], depth });
				}
				mBack = true;
				mBackOn = feedback.frame;
				// The shapes' words: the impostors wanted, how finely and how near, and by how many copies at each size.
				const uint32_t* shapeWords = words + kFeedbackHead + size_t{ capacity } * 3;
				mImpostors->told(std::span<const uint32_t>(shapeWords, feedback.told),
					std::span<const uint32_t>(shapeWords + feedback.told, size_t{ feedback.told } * ImpostorRule::kSfeImpostorCounts),
					feedback.frame);
				// Past its room: the next one as large as was asked.
				const uint32_t asked = (std::max)(words[0], words[1]);
				if (asked > mFeedbackCapacity) {
					mFeedbackCapacity = static_cast<uint32_t>(roomFor(asked + asked / 4, 4096));
				}
				rhi->unmapBuffer(feedback.buffer);
			}
		}
		// The checks taken in this slot's last frame.
		for (size_t i = 0; i < mChecks.size();) {
			if (mChecks[i]->frameSlot == frameSlot && mChecks[i]->upload < mUploads) {
				compare(*mChecks[i]);
				retire(mChecks[i]->copy);
				retire(mChecks[i]->draws);
				mChecks.erase(mChecks.begin() + static_cast<std::ptrdiff_t>(i));
			}
			else {
				++i;
			}
		}
	}

	uint32_t SceneCopies::prepare(std::shared_ptr<SceneCopiesView>& state, const uint32_t slot) {
		if (!state) {
			state = std::make_shared<SceneCopiesView>();
		}
		auto& view = *state;
		view.slots((std::max<size_t>)(size_t{ slot } + 1, size_t{ frameSlots() } * 2));
		// What the walk of this slot asked for when it was last used: its lists as large, and a little more.
		if (view.countsWritten[slot] && view.countsBack[slot]) {
			view.countsWritten[slot] = 0;
			auto* rhi = device();
			if (const auto* counts = static_cast<const Counters*>(rhi->mapBuffer(view.countsBack[slot], MapMode::Read))) {
				const auto grow = [](uint32_t& capacity, const uint32_t asked) {
					if (asked > capacity) {
						capacity = static_cast<uint32_t>(roomFor(size_t{ asked } + asked / 4, capacity));
					}
				};
				grow(view.pendingCapacity, counts->pending);
				grow(view.itemCapacity, counts->voxelItems);
				grow(view.brickCapacity, counts->bricks);
				grow(view.brickWordedCapacity, counts->bricksWorded);
				grow(view.regionCapacity, counts->copies);
				grow(view.impostorCapacity, counts->impostors);
				grow(view.impostorWordedCapacity, counts->impostorsWorded);
				rhi->unmapBuffer(view.countsBack[slot]);
			}
		}
		return view.regionCapacity;
	}

	bool SceneCopies::cull(const CommandListHandle cmd, std::shared_ptr<SceneCopiesView>& state, const CullInputs& in) {
		const uint32_t bins = in.list < kLists ? mBinCounts[in.list] : 0u;
		if (bins == 0 || !mNodesPipeline || !mBinBuffers[in.list] || !mNodes || !mCells || !mShapeOfBuffer) {
			return false;
		}
		SFE_PROFILE_ZONE("Scene copies walk");
		auto* rhi = device();
		const uint32_t slots = frameSlots();
		const uint32_t frameSlot = rhi->frameInFlight() % slots;
		if (mFeedback.size() < slots) {
			mFeedback.resize(slots);
		}
		// The frame's first walk: what this slot's last frame told of read back, and its feedback emptied by the walk.
		const bool first = mFeedbackUpload != mUploads;
		if (first) {
			{
				SFE_PROFILE_ZONE("Scene copies read back");
				readBack(frameSlot);
			}
			mFeedbackUpload = mUploads;
		}
		auto& feedback = mFeedback[frameSlot];
		const uint32_t shapes = mImpostors->shapeCount();
		if (first && shapes > mFeedbackShapes) {
			mFeedbackShapes = static_cast<uint32_t>(roomFor(size_t{ shapes } + shapes / 4, 1024));
		}
		if (first && (!feedback.buffer || feedback.capacity < mFeedbackCapacity || feedback.shapes < mFeedbackShapes)) {
			retire(feedback.work);
			retire(feedback.buffer);
			feedback.capacity = mFeedbackCapacity;
			feedback.shapes = mFeedbackShapes;
			// Written where the walks' atomics are fast, read back from where the CPU reads fast (endFrame).
			feedback.work = makeBuffer(feedback.words() * sizeof(uint32_t), BufferUsage::Storage, CpuAccess::None, nullptr, "Scene copies feedback");
			feedback.buffer = makeBuffer(feedback.words() * sizeof(uint32_t), BufferUsage::None, CpuAccess::Read, nullptr, "Scene copies feedback back");
		}
		if (!feedback.work || !feedback.buffer) {
			return false;
		}
		// The shapes the walks of the frame tell of: as many as its first walk emptied the words of.
		const uint32_t told = (std::min)(shapes, feedback.shapes);
		if (first) {
			feedback.told = told;
			feedback.frame = Pending::drawn();
			mWalked.store(feedback.frame);
		}
		feedback.written = true;

		prepare(state, in.slot);
		auto& view = *state;
		const size_t objects = (std::max)(mShapeOf.size(), size_t{ 1 });
		// Its lists as large as its walks asked for: made anew, larger, where they are not.
		const auto room = [&](BufferHandle& buffer, size_t& made, const size_t wanted, const size_t stride, const BufferUsage usage, const char* name) {
			if (!buffer || made < wanted) {
				retire(buffer);
				made = wanted;
				buffer = makeBuffer(made * stride, usage, CpuAccess::None, nullptr, name);
			}
		};
		size_t countersMade = view.counters ? 1 : 0;
		room(view.counters, countersMade, 1, kCountersSize, BufferUsage::Storage | BufferUsage::Indirect, "Scene walk counters");
		room(view.reached, view.reachedCapacity, roomFor((std::max)(mNodeSlots, 1u), 256), sizeof(uint32_t), BufferUsage::Storage, "Scene walk cells");
		room(view.items, view.itemsMade, view.itemCapacity, 4 * sizeof(uint32_t), BufferUsage::Storage, "Scene walk voxel items");
		room(view.pending, view.pendingMade, view.pendingCapacity, 4 * sizeof(uint32_t), BufferUsage::Storage, "Scene walk parts");
		room(view.binCounts, view.binCapacity, roomFor(bins, 256), 2 * sizeof(uint32_t), BufferUsage::Storage, "Scene walk bins");
		// The bricks and the impostors of copies with no words of their own, then of those with.
		room(view.bricks, view.bricksMade, size_t{ view.brickCapacity } + view.brickWordedCapacity, 4 * sizeof(uint32_t), BufferUsage::Storage,
			"Scene walk bricks");
		room(view.impostorItems, view.impostorsMade, size_t{ view.impostorCapacity } + view.impostorWordedCapacity, 2 * sizeof(uint32_t),
			BufferUsage::Storage, "Scene walk impostors");
		room(view.lastSeen, view.lastSeenCapacity, roomFor(objects, 1024), sizeof(uint32_t), BufferUsage::Storage, "Scene walk last seen");
		if (!view.walks[in.slot]) {
			view.walks[in.slot] = makeBuffer(sizeof(WalkParams), BufferUsage::Storage, CpuAccess::Write, nullptr, "Scene walk");
		}
		if (!view.countsBack[in.slot]) {
			view.countsBack[in.slot] = makeBuffer(kCountersSize, BufferUsage::None, CpuAccess::Read, nullptr, "Scene walk counters back");
		}

		WalkParams params;
		params.eye[0] = in.eye.x;
		params.eye[1] = in.eye.y;
		params.eye[2] = in.eye.z;
		params.eye[3] = in.pixelsPerUnit;
		params.forward[0] = in.forward.x;
		params.forward[1] = in.forward.y;
		params.forward[2] = in.forward.z;
		params.forward[3] = in.nearPlane;
		params.camera[0] = in.eye.x;
		params.camera[1] = in.eye.y;
		params.camera[2] = in.eye.z;
		params.camera[3] = in.nearFade;
		params.perspective = in.perspective ? 1u : 0u;
		params.threshold = in.threshold;
		params.sharp = in.sharp;
		params.viewMask = 1u << in.list;
		params.nodeCount = mNodeSlots;
		params.finestEdge = mTree.options().cell;
		params.cellVoxels = static_cast<float>(mAggregates.options().voxels);
		params.voxels = kVoxelsDrawn ? 1u : 0u;
		params.binCount = bins;
		params.region = in.region;
		params.regionCapacity = view.regionCapacity;
		params.pendingCapacity = view.pendingCapacity;
		params.itemCapacity = view.itemCapacity;
		params.brickCapacity = view.brickCapacity;
		params.feedbackCapacity = feedback.capacity;
		params.nearBins = in.list == kGBuffer ? 1u : 0u;
		params.show = kShowVoxels && in.list == kGBuffer ? 1u : 0u;
		params.impostors = kImpostorsDrawn && mImpostors->records() ? 1u : 0u;
		params.shapeCount = (std::min)(feedback.told, shapes);
		params.impostorCapacity = view.impostorCapacity;
		params.copyPixels = kCopyPixels;
		params.brickWordedCapacity = view.brickWordedCapacity;
		params.impostorWordedCapacity = view.impostorWordedCapacity;
		rhi->updateBuffer(view.walks[in.slot], 0, sizeof(params), &params);

		const auto or_ = [this](const BufferHandle buffer) { return buffer ? buffer : mEmpty; };
		const std::array<BufferHandle, kWalkBindings.size()> walkBuffers = { in.transforms, in.meshes, in.cullView, or_(in.pyramid), mNodes, mItems, mCells,
			mShapeOfBuffer, or_(mShapeBuffer), or_(mPartBuffer), mBinBuffers[in.list], or_(mModelBuffer), or_(mLevelBuffer), or_(mModelBrickBuffer),
			or_(mCellBricks.buffer), view.walks[in.slot], view.counters, view.reached, view.items, view.pending, view.binCounts, in.visible, in.commands,
			view.bricks, view.lastSeen, feedback.work, or_(mModelVoxelBuffer), or_(mCellVoxels.buffer), or_(mCellSources.buffer),
			or_(mImpostors->records()), view.impostorItems };
		const auto write = [&](DescriptorSetHandle& set, std::vector<uint32_t>& bound, const DescriptorSetLayoutHandle layout, const auto& bindings,
			const auto& buffers) {
			if (!set) {
				set = rhi->allocateDescriptorSet(layout);
			}
			std::vector<uint32_t> ids;
			for (const auto buffer : buffers) {
				ids.push_back(buffer.id);
			}
			// Written only when a buffer was replaced: a write to a set that is bound costs a copy.
			if (ids != bound) {
				bound = std::move(ids);
				std::vector<WriteDescriptor> writes;
				for (size_t i = 0; i < bindings.size(); ++i) {
					writes.push_back({ .set = set, .binding = bindings[i], .buffers{ { buffers[i] } } });
				}
				rhi->updateDescriptorSets(writes);
			}
		};
		write(view.walkSets[in.slot], view.walkIds[in.slot], mWalkLayout, kWalkBindings, walkBuffers);

		Walk walk;
		walk.state = state;
		walk.in = in;
		walk.bins = bins;
		walk.frameSlot = frameSlot;
		walk.first = first;
		walk.feedbackCapacity = feedback.capacity;
		walk.params.voxels = params.voxels;
		walk.params.impostors = params.impostors;
		walk.params.shapeCount = params.shapeCount;
		if (mBatching) {
			mWalks.push_back(std::move(walk));
			return true;
		}
		record(cmd, std::span<Walk>(&walk, 1));
		return true;
	}

	void SceneCopies::beginWalks() {
		mBatching = true;
	}

	void SceneCopies::endWalks(const CommandListHandle cmd) {
		mBatching = false;
		if (!mWalks.empty()) {
			record(cmd, mWalks);
			mWalks.clear();
		}
	}

	void SceneCopies::record(const CommandListHandle cmd, const std::span<Walk> walks) {
		auto* rhi = device();
		const auto or_ = [this](const BufferHandle buffer) { return buffer ? buffer : mEmpty; };
		const auto run = [&](const Walk& walk, const PipelineHandle pipeline, const Step& step) {
			rhi->cmdBindPipeline(cmd, pipeline);
			rhi->cmdBindDescriptorSets(cmd, pipeline, 0, &walk.state->walkSets[walk.in.slot], 1);
			rhi->cmdPushConstants(cmd, pipeline, ShaderStage::Compute, &step, sizeof(step));
		};
		// Each step for every walk, then one barrier for them all: the walks of independent views wait on each other's
		// steps, not each on its own.
		const auto each = [&](const auto& pick, const auto& body) {
			for (auto& walk : walks) {
				if (pick(walk.in)) {
					body(walk, *walk.state, walk.in);
				}
			}
		};
		const auto all = [](const CullInputs&) { return true; };
		const auto cells = [](const CullInputs& in) { return in.occlusion != 2; };
		const auto bricks = [](const CullInputs& in) { return in.occlusion != 1; };
		const bool anyCells = std::any_of(walks.begin(), walks.end(), [&](const Walk& walk) { return cells(walk.in); });
		const bool anyBricks = std::any_of(walks.begin(), walks.end(), [&](const Walk& walk) { return bricks(walk.in); });
		each(all, [&](const Walk& walk, SceneCopiesView&, const CullInputs& in) {
			Step clear;
			clear.mode = in.occlusion == 2 ? 1u : 0u;
			clear.first = walk.first ? 1u : 0u;
			clear.capacity = walk.feedbackCapacity;
			run(walk, mClearPipeline, clear);
			rhi->cmdDispatch(cmd, ((std::max)(walk.bins * 2, walk.params.shapeCount) + kLocalSize - 1) / kLocalSize, 1, 1);
		});
		rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
		// The cells once a frame: the second phase takes the copies of those the first reached. They count themselves into the
		// copies' dispatch as they are reached.
		if (anyCells) {
			each(cells, [&](const Walk& walk, SceneCopiesView&, const CullInputs&) {
				run(walk, mNodesPipeline, {});
				rhi->cmdDispatch(cmd, ((std::max)(mNodeSlots, 1u) + kLocalSize - 1) / kLocalSize, 1, 1);
			});
			rhi->cmdPipelineBarrier(cmd, kComputeToIndirect);
		}
		each(all, [&](const Walk& walk, SceneCopiesView& view, const CullInputs&) {
			run(walk, mCopiesPipeline, {});
			rhi->cmdDispatchIndirect(cmd, view.counters, kCopiesArgs);
		});
		rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
		// The bins, and the next step's dispatches from what the copies counted (at least one workgroup for them).
		each(all, [&](const Walk& walk, SceneCopiesView&, const CullInputs&) {
			run(walk, mBinsPipeline, {});
			rhi->cmdDispatch(cmd, (std::max)((walk.bins + kLocalSize - 1) / kLocalSize, 1u), 1, 1);
		});
		rhi->cmdPipelineBarrier(cmd, kComputeToIndirect);
		// The voxels in the second phase, against the pyramid of what the first drew, or in a view's one.
		each(all, [&](const Walk& walk, SceneCopiesView& view, const CullInputs& in) {
			run(walk, mScatterPipeline, {});
			rhi->cmdDispatchIndirect(cmd, view.counters, kScatterArgs);
			if (bricks(in)) {
				run(walk, mBricksPipeline, {});
				rhi->cmdDispatchIndirect(cmd, view.counters, kBricksArgs);
			}
		});
		if (anyBricks) {
			rhi->cmdPipelineBarrier(cmd, kComputeToCompute);
			each(bricks, [&](const Walk& walk, SceneCopiesView& view, const CullInputs& in) {
				run(walk, mArgsPipeline, {});
				rhi->cmdDispatch(cmd, 1, 1, 1);
			const std::array<BufferHandle, kDrawBindings.size()> drawBuffers = { mCells, mShapeOfBuffer, or_(mShapeBuffer), or_(mPartBuffer),
				or_(mModelBuffer), or_(mLevelBuffer), or_(mModelBrickBuffer), or_(mCellBricks.buffer), view.items, view.bricks, or_(mModelVoxelBuffer),
				or_(mCellVoxels.buffer), or_(mCellSources.buffer), or_(mImpostors->records()), view.impostorItems };
			const std::array<TextureHandle, kDrawImages.size()> drawImages = { mImpostors->colour(), mImpostors->shape(), mImpostors->surface() };
			// Written only when a buffer or a picture was replaced, as the walk's.
			auto& set = view.drawSets[in.slot];
			if (!set) {
				set = rhi->allocateDescriptorSet(mDrawLayout);
			}
			std::vector<uint32_t> ids;
			for (const auto buffer : drawBuffers) {
				ids.push_back(buffer.id);
			}
			for (const auto texture : drawImages) {
				ids.push_back(texture.id);
			}
			if (ids != view.drawIds[in.slot]) {
				view.drawIds[in.slot] = std::move(ids);
				std::vector<WriteDescriptor> writes;
				for (size_t i = 0; i < kDrawBindings.size(); ++i) {
					writes.push_back({ .set = set, .binding = kDrawBindings[i], .buffers{ { drawBuffers[i] } } });
				}
				for (size_t i = 0; i < kDrawImages.size(); ++i) {
					WriteDescriptor image;
					image.set = set;
					image.binding = kDrawImages[i];
					image.images = { DescriptorImageInfo{ drawImages[i], mImpostors->sampler() } };
					writes.push_back(image);
				}
				rhi->updateDescriptorSets(writes);
			}
			view.drawSlot = in.slot;
			});
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Compute, PipelineStage::Transfer | PipelineStage::Host, AccessMask::ShaderWrite,
			AccessMask::TransferRead | AccessMask::HostRead });
		for (auto& walk : walks) {
			auto& view = *walk.state;
			const auto& in = walk.in;
			const auto& params = walk.params;
			// Its counters, for its lists' room when this slot comes round; the feedback for the host.
			rhi->cmdCopyBuffer(cmd, view.counters, view.countsBack[in.slot], 0, 0, kCountersSize);
			view.countsWritten[in.slot] = 1;

			// The check: this walk's lists copied out, and the CPU's walk of the same view as everything stands now. Every view
			// that walks the cells in the frame it is asked in, each once; a first phase's walk against the last frame's depth,
			// which the CPU's walk has not (copies hidden behind it the CPU's alone).
			const bool checkingFrame = std::any_of(mChecks.begin(), mChecks.end(), [&](const auto& c) { return c->upload == mUploads; });
			// A second phase in the frame checked: its counters and its first bricks, what its voxels' draw takes.
			if (in.occlusion == 2 && checkingFrame) {
				auto check = std::make_unique<Check>();
				check->upload = mUploads;
				check->frameSlot = walk.frameSlot;
				check->countsOnly = true;
				check->brickCapacity = view.brickCapacity;
				check->view = "G-buffer, second phase";
				check->copy = makeBuffer(kCountersSize + 64 * 16, BufferUsage::None, CpuAccess::Read, nullptr, "Scene walk check");
				rhi->cmdCopyBuffer(cmd, view.counters, check->copy, 0, 0, kCountersSize);
				rhi->cmdCopyBuffer(cmd, view.bricks, check->copy, 0, kCountersSize, (std::min<size_t>)(size_t{ view.brickCapacity }, 64) * 16);
				mChecks.push_back(std::move(check));
			}
			const bool checking = in.occlusion != 2 && (kTreeCheck || checkingFrame);
			if (checking) {
				kTreeCheck = false;
				auto check = std::make_unique<Check>();
				check->upload = mUploads;
				check->frameSlot = walk.frameSlot;
				check->itemCapacity = view.itemCapacity;
				check->pendingCapacity = view.pendingCapacity;
				check->impostorCapacity = view.impostorCapacity;
				check->impostorWordedCapacity = view.impostorWordedCapacity;
				const size_t itemsBytes = size_t{ view.itemCapacity } * 16;
				const size_t pendingBytes = size_t{ view.pendingCapacity } * 16;
				const size_t impostorBytes = (size_t{ view.impostorCapacity } + view.impostorWordedCapacity) * 8;
				check->copy = makeBuffer(kCountersSize + itemsBytes + pendingBytes + impostorBytes, BufferUsage::None, CpuAccess::Read, nullptr,
					"Scene walk check");
				rhi->cmdCopyBuffer(cmd, view.counters, check->copy, 0, 0, kCountersSize);
				rhi->cmdCopyBuffer(cmd, view.items, check->copy, 0, kCountersSize, itemsBytes);
				rhi->cmdCopyBuffer(cmd, view.pending, check->copy, 0, kCountersSize + itemsBytes, pendingBytes);
				rhi->cmdCopyBuffer(cmd, view.impostorItems, check->copy, 0, kCountersSize + itemsBytes + pendingBytes, impostorBytes);
				check->bins = mBins[in.list];
				check->region = in.region;
				check->regionCapacity = view.regionCapacity;
				{
					const size_t binsBytes = check->bins.size() * 8;
					const size_t commandsBytes = check->bins.size() * 20;
					const size_t visibleBytes = size_t{ view.regionCapacity } * 16;
					check->draws = makeBuffer(binsBytes + commandsBytes + visibleBytes, BufferUsage::None, CpuAccess::Read, nullptr, "Scene walk check draws");
					rhi->cmdCopyBuffer(cmd, view.binCounts, check->draws, 0, 0, binsBytes);
					for (size_t b = 0; b < check->bins.size(); ++b) {
						rhi->cmdCopyBuffer(cmd, in.commands, check->draws, size_t{ check->bins[b].batch } * 20, binsBytes + b * 20, 20);
					}
					rhi->cmdCopyBuffer(cmd, in.visible, check->draws, size_t{ in.region } * 16, binsBytes + commandsBytes, visibleBytes);
				}
				SceneAggregates::View cpu;
				cpu.copyPixels = kCopyPixels;
				cpu.cull = in.cull;
				cpu.eye = in.eye;
				cpu.forward = in.forward;
				cpu.pixelsPerUnit = in.pixelsPerUnit;
				cpu.perspective = in.perspective;
				cpu.nearPlane = in.nearPlane;
				cpu.threshold = in.threshold;
				std::vector<uint32_t> copies;
				std::vector<SceneAggregates::Wanted> wanted;
				mAggregates.walk(cpu, copies, check->cells, &wanted);
				check->wanted = wanted.size();
				{
					char about[512];
					const auto& near = in.cull.shapes[0];
					std::snprintf(about, sizeof(about), "the tree %zu copies in %zu cells, %u cells sent; the view %u %s (the first %.3f %.3f %.3f %.1f), "
						"mask %u, from %.1f %.1f, %.3f texels a metre (at least %.2f), eye %.1f %.1f %.1f, the CPU's walk %zu copies",
						mTree.size(), mTree.nodes().size(), mNodeSlots, in.cull.shapeCount, in.cull.spheres ? "spheres" : "planes", near.x, near.y, near.z,
						near.w, in.cull.mask, in.cull.from.x, in.cull.from.y, in.cull.texelsPerMetre, in.cull.minTexels, in.eye.x, in.eye.y, in.eye.z,
						copies.size());
					check->about = about;
				}
				// A copy's impostor first, where it is made and shows within the threshold (scene_copies.cs).
				const auto& impostors = mImpostors->sent();
				const auto bandOf = [&](const uint32_t object) {
					const float perMetre = mAggregates.pixelsOf(cpu, object, 1.f);
					const float far = perMetre > 0.f ? cpu.pixelsPerUnit / perMetre : 1e9f;
					return far < 50.f ? 0 : far < 100.f ? 1 : far < 200.f ? 2 : far < 400.f ? 3 : 4;
				};
				for (const uint32_t object : copies) {
					const uint32_t shape = shapeOf(object);
					if (params.voxels != 0u && params.impostors != 0u && shape < params.shapeCount && shape < impostors.size()) {
						const auto& impostor = impostors[shape];
						const bool wanted = impostor.best > 0.f
							&& ImpostorRule::sfeImpostorShows(mAggregates.pixelsOf(cpu, object, impostor.best), cpu.threshold);
						if (wanted && impostor.layer != SceneImpostors::kNone && impostor.error > 0.f
							&& ImpostorRule::sfeImpostorShows(mAggregates.pixelsOf(cpu, object, impostor.error), cpu.threshold)) {
							check->impostorCopies.push_back(object);
							++check->farByWay[0][bandOf(object)];
							continue;
						}
						if (impostor.best <= 0.f) {
							++check->noImpostor;
						}
						else if (!wanted) {
							++check->wouldShow;
						}
						else {
							++check->notMade;
							check->shapesNotMade.insert(shape);
						}
					}
					const uint32_t model = shape < mShapes.size() ? mShapes[shape].model : kNone;
					const uint32_t level = mAggregates.levelOf(cpu, object);
					if (kVoxelsDrawn && model != kNone && level < mModelRecords[model].levelCount) {
						check->voxelCopies.emplace_back(object, mModelRecords[model].firstLevel + level);
						++check->farByWay[1][bandOf(object)];
					}
					else {
						check->triangleCopies.push_back(object);
						++check->farByWay[2][bandOf(object)];
					}
				}
				// The shapes most drawn by their triangles 200 m off and further: how large, whether they have an impostor or voxels.
				{
					std::map<uint32_t, uint32_t> byShape;
					for (const uint32_t object : check->triangleCopies) {
						if (bandOf(object) >= 3) {
							++byShape[shapeOf(object)];
						}
					}
					std::vector<std::pair<uint32_t, uint32_t>> most(byShape.begin(), byShape.end());
					std::sort(most.begin(), most.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
					std::string list;
					for (size_t i = 0; i < most.size() && i < 10; ++i) {
						const uint32_t shape = most[i].first;
						const auto* impostor = shape < impostors.size() ? &impostors[shape] : nullptr;
						const uint32_t model = shape < mShapes.size() ? mShapes[shape].model : kNone;
						// Its alone level's edge and the finest's, and the size of its impostor's place (9 none).
						float aloneEdge = -1.f;
						float finestEdge = -1.f;
						uint32_t alone = 0;
						if (model != kNone && mModelRecords[model].levelCount > 0) {
							const auto& rec = mModelRecords[model];
							alone = (std::min)(rec.alone, rec.levelCount - 1);
							aloneEdge = mLevelRecords[rec.firstLevel + alone].edge;
							finestEdge = mLevelRecords[rec.firstLevel].edge;
						}
						const uint32_t placeSize = impostor && impostor->layer != SceneImpostors::kNone ? ImpostorRule::sfeImpostorPlaceSize(impostor->place) : 9u;
						char one[320];
						std::snprintf(one, sizeof(one), " [shape %u: %u copies, radius %.2f, impostor %.3f made %u err %.3f, voxel levels %d alone %u edge %.3f finest %.3f, parts %u]",
							shape, most[i].second, impostor ? impostor->radius : -1.f, impostor ? impostor->best : -1.f, placeSize, impostor ? impostor->error : -1.f,
							model != kNone ? static_cast<int>(mModelRecords[model].levelCount) : -1, alone, aloneEdge, finestEdge,
							shape < mShapes.size() ? mShapes[shape].partCount : 0u);
						list += one;
					}
					if (!list.empty()) {
						LogsModule::Logger::LOG_INFO("Scene walk check: drawn by triangles 200 m off and further, by shape:%s", list.c_str());
					}
				}
				if (!kVoxelsDrawn) {
					check->cells.clear();
				}
				check->view = in.list == kGBuffer ? (in.occlusion == 1 ? "G-buffer, first phase" : "G-buffer") : in.perspective ? "shadow (by the camera)"
					: "shadow cascade";
				mChecks.push_back(std::move(check));
			}
		}
		rhi->cmdPipelineBarrier(cmd, { PipelineStage::Transfer, PipelineStage::Compute | PipelineStage::Host, AccessMask::TransferRead
			| AccessMask::TransferWrite, AccessMask::ShaderWrite | AccessMask::HostRead });
	}

	void SceneCopies::compare(Check& check) {
		auto* rhi = device();
		const auto* bytes = static_cast<const uint8_t*>(rhi->mapBuffer(check.copy, MapMode::Read));
		if (!bytes) {
			return;
		}
		Counters counters;
		std::memcpy(&counters, bytes, sizeof(counters));
		if (check.countsOnly) {
			uint32_t draw[4];
			std::memcpy(draw, bytes + kDrawArgs, sizeof(draw));
			uint32_t reached = 0;
			std::memcpy(&reached, bytes + kCopiesArgs, sizeof(reached));
			std::string first;
			for (uint32_t i = 0; i < (std::min)(counters.bricks, 6u); ++i) {
				uint32_t brick[4];
				std::memcpy(brick, bytes + kCountersSize + size_t{ i } * 16, sizeof(brick));
				char line[96];
				std::snprintf(line, sizeof(line), " [item %u brick %u box %u]", brick[0], brick[1], brick[2]);
				first += line;
			}
			rhi->unmapBuffer(check.copy);
			LogsModule::Logger::LOG_INFO("Scene walk check (%s view): %u voxel items, %u bricks of %u, the draw %u vertices %u instances; reached %u, pending %u;%s",
				check.view.c_str(), counters.voxelItems, counters.bricks, check.brickCapacity, draw[0], draw[1], reached, counters.pending, first.c_str());
			return;
		}
		const uint32_t items = (std::min)(counters.voxelItems, check.itemCapacity);
		const uint32_t pending = (std::min)(counters.pending, check.pendingCapacity);
		std::vector<uint32_t> cells;
		std::vector<std::pair<uint32_t, uint32_t>> voxelCopies;
		std::vector<uint32_t> triangleCopies;
		for (uint32_t i = 0; i < items; ++i) {
			uint32_t item[4];
			std::memcpy(item, bytes + kCountersSize + size_t{ i } * 16, sizeof(item));
			if (item[0] == 1u) {
				cells.push_back(item[1]);
			}
			else {
				voxelCopies.emplace_back(item[1], item[2]);
			}
		}
		const size_t pendingAt = kCountersSize + size_t{ check.itemCapacity } * 16;
		for (uint32_t i = 0; i < pending; ++i) {
			uint32_t part[4];
			std::memcpy(part, bytes + pendingAt + size_t{ i } * 16, sizeof(part));
			triangleCopies.push_back(part[2]);
		}
		std::vector<uint32_t> impostorCopies;
		const size_t impostorsAt = pendingAt + size_t{ check.pendingCapacity } * 16;
		// Those with no words of their own, then those with.
		for (uint32_t i = 0; i < (std::min)(counters.impostors, check.impostorCapacity); ++i) {
			uint32_t item[2];
			std::memcpy(item, bytes + impostorsAt + size_t{ i } * 8, sizeof(item));
			impostorCopies.push_back(item[0]);
		}
		for (uint32_t i = 0; i < (std::min)(counters.impostorsWorded, check.impostorWordedCapacity); ++i) {
			uint32_t item[2];
			std::memcpy(item, bytes + impostorsAt + (size_t{ check.impostorCapacity } + i) * 8, sizeof(item));
			impostorCopies.push_back(item[0]);
		}
		rhi->unmapBuffer(check.copy);
		// The bins' commands: each with its copies drawn from its place in the region, the region's instances named.
		if (const auto* draws = check.draws ? static_cast<const uint8_t*>(rhi->mapBuffer(check.draws, MapMode::Read)) : nullptr) {
			const size_t bins = check.bins.size();
			size_t filled = 0;
			size_t instances = 0;
			size_t wrong = 0;
			std::string first;
			for (size_t b = 0; b < bins; ++b) {
				uint32_t counts[2];
				uint32_t command[5];
				std::memcpy(counts, draws + b * 8, sizeof(counts));
				std::memcpy(command, draws + bins * 8 + b * 20, sizeof(command));
				if (counts[0] == 0 && command[1] == 0) {
					continue;
				}
				++filled;
				instances += counts[0];
				const bool right = command[1] == counts[0] && command[4] == check.region + counts[1] && command[0] > 0;
				if (!right) {
					++wrong;
				}
				if (first.size() < 600) {
					char line[200];
					std::snprintf(line, sizeof(line), " [bin %zu batch %u mesh %u: %u from %u; command %u indices, %u instances from %u, index %u, vertex %d]",
						b, check.bins[b].batch, check.bins[b].mesh, counts[0], counts[1], command[0], command[1], command[4], command[2],
						static_cast<int>(command[3]));
					first += line;
				}
			}
			std::string shown;
			for (uint32_t i = 0; i < (std::min)(static_cast<uint32_t>(instances), 4u) && i < check.regionCapacity; ++i) {
				uint32_t instance[4];
				std::memcpy(instance, draws + bins * 28 + size_t{ i } * 16, sizeof(instance));
				char line[96];
				std::snprintf(line, sizeof(line), " [entity %u material %u]", instance[0], instance[1]);
				shown += line;
			}
			rhi->unmapBuffer(check.draws);
			LogsModule::Logger::LOG_INFO("Scene walk check draws: %zu bins, %zu with copies, %zu copies, %zu commands wrong; region from %u, room %u;%s; the region's first:%s",
				bins, filled, instances, wrong, check.region, check.regionCapacity, first.c_str(), shown.c_str());
		}

		const auto sorted = [](auto& list) {
			std::sort(list.begin(), list.end());
			list.erase(std::unique(list.begin(), list.end()), list.end());
		};
		sorted(cells);
		sorted(voxelCopies);
		sorted(triangleCopies);
		sorted(check.cells);
		sorted(check.voxelCopies);
		sorted(check.triangleCopies);
		sorted(impostorCopies);
		sorted(check.impostorCopies);
		const auto apart = [](const auto& a, const auto& b) {
			std::remove_cvref_t<decltype(a)> out;
			std::set_difference(a.begin(), a.end(), b.begin(), b.end(), std::back_inserter(out));
			return out.size();
		};
		// A copy's parts each culled by its own box may leave a copy the CPU takes with none drawn: counted, not a fault.
		const size_t trianglesOnlyGpu = apart(triangleCopies, check.triangleCopies);
		const bool same = apart(cells, check.cells) == 0 && apart(check.cells, cells) == 0 && apart(voxelCopies, check.voxelCopies) == 0
			&& apart(check.voxelCopies, voxelCopies) == 0 && apart(impostorCopies, check.impostorCopies) == 0
			&& apart(check.impostorCopies, impostorCopies) == 0 && trianglesOnlyGpu == 0;
		LogsModule::Logger::LOG_INFO("Scene walk check: %s", check.about.c_str());
		LogsModule::Logger::LOG_INFO("Scene walk check (%s view): %s. Cells drawn: GPU %zu, CPU %zu, only GPU %zu, only CPU %zu. Copies as voxels: "
			"GPU %zu, CPU %zu, only GPU %zu, only CPU %zu. Copies by triangles: GPU %zu, CPU %zu, only GPU %zu, only CPU %zu (all their parts out of "
			"view). Cells the CPU wants made: %zu. Lists: %u of %u voxel items, %u of %u parts.", check.view.c_str(), same ? "the same" : "DIFFERENT",
			cells.size(), check.cells.size(), apart(cells, check.cells), apart(check.cells, cells), voxelCopies.size(), check.voxelCopies.size(),
			apart(voxelCopies, check.voxelCopies), apart(check.voxelCopies, voxelCopies), triangleCopies.size(), check.triangleCopies.size(),
			trianglesOnlyGpu, apart(check.triangleCopies, triangleCopies), check.wanted, counters.voxelItems, check.itemCapacity, counters.pending,
			check.pendingCapacity);
		LogsModule::Logger::LOG_INFO("Scene walk check (%s view): copies as impostors: GPU %zu, CPU %zu, only GPU %zu, only CPU %zu; %u of %u listed.",
			check.view.c_str(), impostorCopies.size(), check.impostorCopies.size(), apart(impostorCopies, check.impostorCopies),
			apart(check.impostorCopies, impostorCopies), counters.impostors + counters.impostorsWorded, check.impostorCapacity + check.impostorWordedCapacity);
		const auto bands = [](const std::array<size_t, 5>& b) {
			return std::to_string(b[0]) + "/" + std::to_string(b[1]) + "/" + std::to_string(b[2]) + "/" + std::to_string(b[3]) + "/" + std::to_string(b[4]);
		};
		LogsModule::Logger::LOG_INFO("Scene walk check (%s view): not as impostors on the CPU: %zu with none, %zu not made (%zu shapes), %zu would show; "
			"by distance (50/100/200/400 m/further): impostors %s, voxels %s, triangles %s.", check.view.c_str(), check.noImpostor, check.notMade,
			check.shapesNotMade.size(), check.wouldShow, bands(check.farByWay[0]).c_str(), bands(check.farByWay[1]).c_str(),
			bands(check.farByWay[2]).c_str());
	}

	void SceneCopies::measureNeed(const CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& seen, const NeedInputs& in) {
		const auto items = static_cast<uint32_t>(mTree.items().size());
		if (items == 0 || (in.words == 0 && in.meshWords == 0) || !mNeedPipeline || !mItems || !mShapeOfBuffer || !in.transforms || !in.meshes
			|| !in.need) {
			return;
		}
		auto* rhi = device();
		const uint32_t slots = frameSlots();
		const uint32_t slot = rhi->frameInFlight() % slots;
		if (mNeedSets.size() < slots) {
			mNeedSets.resize(slots);
			mNeedIds.resize(slots);
		}
		const bool known = seen && seen->lastSeen;
		// The voxels' models and levels, for whether a copy shows as its voxels.
		const std::array<BufferHandle, kNeedBindings.size()> buffers = { in.transforms, in.meshes, mItems, mShapeOfBuffer, mShapeBuffer ? mShapeBuffer : mEmpty,
			mPartBuffer ? mPartBuffer : mEmpty, known ? seen->lastSeen : mEmpty, mEmpty, mModelBuffer ? mModelBuffer : mEmpty,
			mLevelBuffer ? mLevelBuffer : mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, mEmpty, in.need };
		if (!mNeedSets[slot]) {
			mNeedSets[slot] = rhi->allocateDescriptorSet(mNeedLayout);
		}
		std::vector<uint32_t> ids;
		for (const auto buffer : buffers) {
			ids.push_back(buffer.id);
		}
		if (ids != mNeedIds[slot]) {
			mNeedIds[slot] = std::move(ids);
			std::vector<WriteDescriptor> writes;
			for (size_t i = 0; i < kNeedBindings.size(); ++i) {
				writes.push_back({ .set = mNeedSets[slot], .binding = kNeedBindings[i], .buffers{ { buffers[i] } } });
			}
			rhi->updateDescriptorSets(writes);
		}
		NeedStep step;
		step.eye[0] = in.eye.x;
		step.eye[1] = in.eye.y;
		step.eye[2] = in.eye.z;
		step.eye[3] = in.pixelsPerMetre;
		step.itemCount = items;
		step.words = in.words;
		step.nearest = in.nearest;
		step.lead = in.lead;
		step.seenKnown = known ? 1u : 0u;
		step.meshBase = in.meshBase;
		step.meshWords = in.meshWords;
		step.pixelsPerUnit = in.pixelsPerUnit;
		step.voxelThreshold = kVoxelsDrawn && mModelBuffer && mLevelBuffer ? in.voxelThreshold : 0.f;
		step.nearPlane = in.nearPlane;
		step.cornerCos = in.cornerCos;
		step.shadowScale = in.shadowScale;
		rhi->cmdBindPipeline(cmd, mNeedPipeline);
		rhi->cmdBindDescriptorSets(cmd, mNeedPipeline, 0, &mNeedSets[slot], 1);
		rhi->cmdPushConstants(cmd, mNeedPipeline, ShaderStage::Compute, &step, sizeof(step));
		rhi->cmdDispatch(cmd, (items + kLocalSize - 1) / kLocalSize, 1, 1);
	}

	void SceneCopies::drawVoxels(const CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& state, const PipelineHandle pipeline,
		const uint32_t parts) const {
		if (!state || state->drawSlot == UINT32_MAX || !state->drawSets[state->drawSlot] || !kVoxelsDrawn) {
			return;
		}
		auto* rhi = device();
		rhi->cmdBindDescriptorSets(cmd, pipeline, 1, &state->drawSets[state->drawSlot], 1);
		// The application's frame data after the sets below it (UserFrameSet::bind): every voxel pipeline lays it out
		// (GpuScene::voxelPipeline), and the G-buffer's reads it in the application's surface hook.
		UserFrameSet::instance().bind(cmd, pipeline);
		if ((parts & kWithoutWords) != 0) {
			rhi->cmdDrawIndirect(cmd, state->counters, kDrawArgs, 1, 16);
		}
		if ((parts & kWithWords) != 0) {
			rhi->cmdDrawIndirect(cmd, state->counters, kDrawWordedArgs, 1, 16);
		}
	}

	void SceneCopies::drawImpostors(const CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& state, const PipelineHandle pipeline,
		const uint32_t parts) const {
		if (!state || state->drawSlot == UINT32_MAX || !state->drawSets[state->drawSlot] || !kVoxelsDrawn || !kImpostorsDrawn) {
			return;
		}
		auto* rhi = device();
		rhi->cmdBindDescriptorSets(cmd, pipeline, 1, &state->drawSets[state->drawSlot], 1);
		UserFrameSet::instance().bind(cmd, pipeline);
		if ((parts & kWithoutWords) != 0) {
			rhi->cmdDrawIndirect(cmd, state->counters, kImpostorArgs, 1, 16);
		}
		if ((parts & kWithWords) != 0) {
			rhi->cmdDrawIndirect(cmd, state->counters, kImpostorWordedArgs, 1, 16);
		}
	}

	void SceneCopies::bakeImpostors(const CommandListHandle cmd) {
		mImpostors->bake(cmd);
	}
}
