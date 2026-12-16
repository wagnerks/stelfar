#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "SceneAggregates.h"
#include "SceneImpostors.h"
#include "SceneTree.h"
#include "core/Pending.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// A view's walk of the scene's copies: its buffers and sets, kept with the view (GpuScene::ViewState::tree).
	struct SceneCopiesView;

	// The scene's copies drawn at any distance, many of a few shapes (a forest's trees), in a tree of cells (SceneTree) with
	// each cell's far representation (SceneAggregates), and the GPU's walk of it for every view: each cell taken or passed
	// over as a whole, those whose aggregate shows within the screen's error and whose largest copy shows no larger than
	// Params Geometry/copyPixels drawn as their voxels in place of everything under them, the rest's copies each drawn as
	// its shape's impostor where that shows within it (SceneImpostors), else as its model's voxels where a level of them
	// does, else by its triangles -- each part in a bin of the draw group it belongs to, a batch of that group whose command
	// the walk writes, so the groups' draws take them with the scene's other instances (GpuScene). The rules are the CPU's,
	// shared (sfe_scene_cull.glsl, sfe_voxel.glsl, sfe_impostor.glsl, sfe_cluster_lod.glsl, sfe_lod.glsl): what the GPU's
	// walk draws is what SceneAggregates::walk does (checked in the running game by Params Geometry/treeCheck).
	//
	// What the views' walks drew as cells and wanted made comes back a few frames later (each frame slot's feedback): the
	// cells wanted are made on the workers, the nearest first, those drawn kept, within the aggregates' budget; each made or
	// let go of goes up to the GPU's pools with the next upload. Each view's lists grow to what its own walks asked for.
	//
	// The copies' ids are their owner's (GpuScene's entity ids, small and dense): their transforms are the scene's, at their
	// id. The tree, the aggregates and what goes up are the main thread's (update); the GPU's side the device's thread's
	// (upload, cull, drawVoxels), the two one after the other as GpuScene's own.
	class SceneCopies {
	public:
		static constexpr uint32_t kNone = UINT32_MAX;
		// The parts of a view's far copies (voxels, impostors) a draw takes: those with no words of their own, drawn by a
		// fragment shader's SFE_NO_WORDS variant, which leaves out the application's code for the kinds that write them --
		// most of the far copies, trees and the like -- and those with (a cell's voxels with them where a copy of its has).
		static constexpr uint32_t kWithoutWords = 1;
		static constexpr uint32_t kWithWords = 2;

		// The lists the copies are drawn into, each a kind of the tree (SceneTree::Item::mask): the G-buffer's and the
		// shadows', GpuScene::List's numbers.
		static constexpr uint32_t kGBuffer = 0;
		static constexpr uint32_t kShadow = 1;
		static constexpr uint32_t kLists = 2;

		// A copy with words of its own (EntityUser), in the word the walk reads its shape by (sfe_scene_tree.glsl's
		// kSfeTreeWorded): above any shape's number.
		static constexpr uint32_t kWorded = 0x80000000u;
		// A part's bin of a group drawn by its clusters (GpuScene::DrawGroup::clustered), in the bin's number: a chain of its
		// mesh's first level alone, drawn whatever the copy's size (sfe_scene_tree.glsl's kSfeTreeClusteredBin).
		static constexpr uint32_t kClusteredBin = 0x40000000u;

		// A shape's part as its model's voxels number them (Voxel::part): its material, its mesh's chain, its bins -- the
		// G-buffer's without the near fade and with it, the shadows', and the G-buffer's two for a copy with words (drawn
		// by the variant of its shaders that reads them, GpuScene::fragmentVariant; kNone while no copy of the shape has
		// any) --, each the chain's first level's, the rest after it. The layout the walk reads (sfe_scene_tree.glsl), std430.
		struct PartRecord {
			uint32_t material = 0;
			uint32_t mesh = 0;
			uint32_t lodCount = 1;
			uint32_t binPlain = kNone;
			uint32_t binNear = kNone;
			uint32_t binShadow = kNone;
			uint32_t binPlainWorded = kNone;
			uint32_t binNearWorded = kNone;
		};
		static_assert(sizeof(PartRecord) == 32);
		// A bin of a list: the batch whose command its copies are drawn by, as the list lays its batches out now, and the
		// mesh it draws.
		struct BinRecord {
			uint32_t batch = 0;
			uint32_t mesh = 0;
		};

		// A copy put in, or changed.
		struct Placement {
			uint32_t object = 0;
			uint32_t shape = 0;
			Math::Mat4 transform{ 1.f };
			Math::Vec3 lo{ 0.f }; // its box in the world
			Math::Vec3 hi{ 0.f };
			uint32_t kinds = 0;   // the lists its shape's parts are drawn into, each 1 << the list's
		};

		// What one view's walk is recorded with: the scene's buffers it reads, the view's it writes, and how it measures
		// what shows -- SceneAggregates::View's measure, and where its copies take the near fade.
		struct CullInputs {
			uint32_t list = kGBuffer;
			uint32_t slot = 0;          // the view's frame slot and phase (GpuScene::prepareView's)
			uint32_t occlusion = 0;     // 0 none, 1 and 2 the phases
			BufferHandle transforms;
			BufferHandle meshes;
			BufferHandle cullView;      // the view's cull parameters (sfe_view_cull.glsl's CullView)
			BufferHandle pyramid;       // the depth pyramid; any buffer without occlusion
			BufferHandle visible;       // the view's instances, the copies' region in them from `region`
			BufferHandle commands;      // its culled commands, the second phase's after the first's
			uint32_t region = 0;
			// The view as SceneTree takes it (for the check against the CPU's walk).
			SceneTree::View cull;
			Math::Vec3 eye{ 0.f };
			Math::Vec3 forward{ 0.f, 0.f, -1.f };
			float pixelsPerUnit = 1.f;
			bool perspective = true;
			float nearPlane = 0.1f;
			float threshold = 1.f;
			float sharp = 1.f;          // the threshold's pixels a pixel of the picture is, an impostor's texel's most (flat: 0)
			float nearFade = 0.f;       // the reach of the near fade round the eye; 0 none
		};

		SceneCopies();
		~SceneCopies();
		SceneCopies(const SceneCopies&) = delete;
		SceneCopies& operator=(const SceneCopies&) = delete;

		// Device's thread, once: the walk's pipelines, the impostors' atlas.
		void init();
		// Whether the walk's pipelines are there to dispatch by (RenderHardwareInterface::pipelinesMade), and the shader of
		// the first that is not: GpuScene puts copies in the tree only once they are.
		RenderHardwareInterface::PipelineMade made(const char** notMade = nullptr) const;

		// Main thread.
		// A shape's parts as its model's voxels number them, those voxels (null for none), and what its impostor is made of
		// (SceneImpostors::setShape). The same shape again: its parts as they are now (its groups made anew).
		void setShape(uint32_t shape, std::span<const PartRecord> parts, std::shared_ptr<const VoxelModel> voxels,
			SceneImpostors::Source impostor);
		// Every shape forgotten (the groups made anew): each is told of again before a copy of it is drawn.
		void clearShapes();
		void place(std::span<const Placement> copies);
		void remove(std::span<const uint32_t> objects);
		bool contains(uint32_t object) const { return mTree.contains(object); }
		// Whether a copy has words of its own (EntityUser): its triangles drawn by its parts' bins for them, its voxels and
		// its impostor in the G-buffer by the variant that reads them (voxel.fs, impostor.fs), and the voxels of a cell that
		// holds its so (CellRecord's flag 8). Kept for an object whether it is placed or not, until told otherwise.
		void setWorded(uint32_t object, bool worded);
		bool worded(uint32_t object) const { return object < mWorded.size() && mWorded[object] != 0; }
		// The shape a copy is drawn as, kNone for one not placed.
		uint32_t shapeOf(uint32_t object) const {
			return object < mShapeOf.size() && mShapeOf[object] != kNone ? mShapeOf[object] & ~kWorded : kNone;
		}
		// A shape's parts as told (setShape); empty for one never told of.
		std::span<const PartRecord> partsOf(uint32_t shape) const;
		size_t size() const { return mTree.size(); }
		// A list's bins, by the numbers the parts name them by.
		void setBins(uint32_t list, std::vector<BinRecord> bins);
		uint32_t binCount(uint32_t list) const { return mBinCounts[list]; }
		// What the views drew and wanted made, as far as it has come back: the aggregates told of, the nearest wanted set to
		// be made, those made put in; what changed of the tree and of them readied for the upload.
		void update();
		const SceneTree& tree() const { return mTree; }
		const SceneAggregates& aggregates() const { return mAggregates; }

		// Device's thread.
		void upload();
		// Before a view's walk, and before its visible instances are made as large as they need to be: its state made, its
		// lists grown to what its walk of this slot asked for when the slot was last used; the copies' slots it needs past
		// the flat instances.
		uint32_t prepare(std::shared_ptr<SceneCopiesView>& state, uint32_t slot);
		// The walk of one view recorded into `cmd` beside its flat cull, before the pack: every bin's command of the list
		// written, and in the second phase or a view without occlusion the voxels it draws listed. False when the list has
		// no bins: nothing recorded.
		bool cull(CommandListHandle cmd, std::shared_ptr<SceneCopiesView>& state, const CullInputs& in);
		// Walks recorded together: from beginWalks each view's cull is set up at once and its steps recorded with the others'
		// at endWalks, a barrier a step for them all where each would wait on its own every step -- views whose walks do not
		// read each other's, a light's cascades, a point light's faces.
		void beginWalks();
		void endWalks(CommandListHandle cmd);
		// After the frame's last walk: what its walks told of copied from where they wrote it, on the device, to where it is
		// read back as the slot comes round (readBack) -- read where the GPU writes, it took a millisecond a frame.
		void endFrame(CommandListHandle cmd);
		// The voxels the view's last walk listed, of `parts` (kWithoutWords, kWithWords), drawn with `pipeline` (voxel.vs and
		// voxel.fs; voxelLayout() its set 1), the pass's own set 0 bound already and its pipeline. Nothing for a view never
		// walked.
		void drawVoxels(CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& state, PipelineHandle pipeline,
			uint32_t parts = kWithoutWords | kWithWords) const;
		// The copies the view's last walk listed as their impostors, drawn with `pipeline` (impostor.vs and impostor.fs, the
		// same set 1), as drawVoxels draws its voxels.
		void drawImpostors(CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& state, PipelineHandle pipeline,
			uint32_t parts = kWithoutWords | kWithWords) const;
		// The impostors set to be made this frame, made (SceneImpostors::bake): outside any render pass, before the views.
		void bakeImpostors(CommandListHandle cmd);
		// Set 1 of the voxels' and the impostors' draws.
		DescriptorSetLayoutHandle voxelLayout() const { return mDrawLayout; }
		// The module `path` names (a variant's name with its define, as loadShader takes it), loaded once and kept while the
		// scene lives: the passes' voxel pipelines made again (a feature switched off and on, a pass remade) load none anew.
		ShaderModuleHandle shader(ShaderStage stage, const std::string& path);
		// What the copies ask of their materials' textures and of their meshes' levels, measured into `need` as gpu_need.cs
		// measures the lists' instances (GpuScene::measureNeed): every copy's parts from the eye in every direction, and apart
		// those `seen` (the G-buffer's view; null: every copy) drew by their triangles on its last frame. After `need` is
		// emptied, before it is read back.
		struct NeedInputs {
			BufferHandle transforms;
			BufferHandle meshes;
			BufferHandle need;
			uint32_t words = 0;      // the materials' words, from the start: 0 none measured
			uint32_t meshBase = 0;   // the meshes' two words a mesh id, from here
			uint32_t meshWords = 0;  // 0 none measured
			float pixelsPerUnit = 0.f; // the camera's (sfeLodPixelsPerUnit)
			Math::Vec3 eye{ 0.f };
			float pixelsPerMetre = 0.f;
			float nearest = 0.f;
			float lead = 0.f;
			// The G-buffer walk's threshold for voxels (0: none drawn, every copy asks for its levels), the camera's near
			// plane, and the cosine of the angle from its axis to a corner of its screen: a copy whose voxels show wherever the
			// camera stands within the lead and however it faces asks for no level.
			float voxelThreshold = 0.f;
			float nearPlane = 0.f;
			float cornerCos = 0.f;
			// The pixels a caster counts as, of the camera's: the shadow views pick its levels by them.
			float shadowScale = 0.f;
		};
		void measureNeed(CommandListHandle cmd, const std::shared_ptr<SceneCopiesView>& seen, const NeedInputs& in);

	private:
		// The layouts the shaders read (sfe_scene_tree.glsl), std430.
		struct ShapeRecord {
			uint32_t firstPart = 0;
			uint32_t partCount = 0;
			uint32_t model = kNone;
			uint32_t pad = 0;
		};
		struct CellRecord {
			float error = 0.f;
			uint32_t kinds = 0;
			uint32_t flags = 0; // 1 known, 2 stands in, 4 held in the pools, 8 a copy its voxels are of has words of its own
			uint32_t brickCount = 0;
			uint32_t firstBrick = 0;
			uint32_t firstVoxel = 0;
			uint32_t firstSource = 0;
			float edge = 0.f;
			float origin[4]{};
		};
		static_assert(sizeof(CellRecord) == 48);
		struct ModelRecord {
			uint32_t firstLevel = 0;
			uint32_t levelCount = 0;
			uint32_t alone = 0;
			uint32_t pad = 0;
		};
		struct LevelRecord {
			float origin[3]{};
			float edge = 0.f;
			uint32_t firstBrick = 0; // in the models' brick pool
			uint32_t brickCount = 0;
			uint32_t firstVoxel = 0; // its model's first voxel in the models' voxel pool: its bricks' firstVoxel count from it
			uint32_t pad = 0;
		};
		static_assert(sizeof(LevelRecord) == 32);

		// A buffer of elements whose ranges are taken and given back: a range given back is taken again by one that fits,
		// the rest go past the end. Grown, it is made anew larger and its owner puts back what it held.
		struct Pool {
			BufferHandle buffer;
			size_t stride = 0;
			size_t capacity = 0;
			size_t end = 0;
			std::vector<std::pair<size_t, size_t>> free; // first, count; sorted by first
			size_t take(size_t count);
			void give(size_t first, size_t count);
		};
		// A cell's aggregate as the pools hold it.
		struct Held {
			std::shared_ptr<const CellAggregate> aggregate;
			size_t firstBrick = 0;
			size_t firstVoxel = 0;
			size_t firstSource = 0;
		};
		// A cell changed since the last upload: its aggregate when it stands in, and what is known of it.
		struct CellChange {
			uint32_t node = 0;
			std::shared_ptr<const CellAggregate> aggregate;
			SceneAggregates::Known known;
		};
		// A model's voxels in the models' pools.
		struct ModelPlace {
			std::shared_ptr<const VoxelModel> voxels;
			size_t firstBrick = 0;
			size_t firstVoxel = 0;
		};
		// A walk's results read back and compared with the CPU's walk of the same view (Geometry/treeCheck).
		struct Check;

		uint32_t modelOf(const std::shared_ptr<const VoxelModel>& voxels);
		// A view's walk set up by cull, its steps recorded by record.
		struct Walk {
			std::shared_ptr<SceneCopiesView> state;
			CullInputs in;
			uint32_t bins = 0;
			uint32_t frameSlot = 0;
			bool first = false; // the frame's first: it empties the feedback
			uint32_t feedbackCapacity = 0;
			struct {
				uint32_t voxels = 0;
				uint32_t impostors = 0;
				uint32_t shapeCount = 0;
			} params; // what its WalkParams said
		};
		void record(CommandListHandle cmd, std::span<Walk> walks);
		// Whether a copy an aggregate's voxels are of has words of its own.
		bool cellWorded(const CellAggregate& aggregate) const;
		void readBack(uint32_t frameSlot);
		void compare(Check& check);

		SceneTree mTree;
		SceneAggregates mAggregates;
		std::unique_ptr<SceneImpostors> mImpostors;

		// Main thread: what the upload takes.
		std::vector<ShapeRecord> mShapes;
		std::vector<PartRecord> mParts;
		std::vector<uint8_t> mWorded;       // by object: 1 where it has words of its own (setWorded)
		std::vector<std::shared_ptr<const VoxelModel>> mShapeVoxels; // by shape
		std::vector<uint32_t> mShapeOf;     // by object
		std::vector<std::pair<uint32_t, uint32_t>> mShapeOfDirty;
		bool mShapesDirty = false;
		std::array<std::vector<BinRecord>, kLists> mBins;
		std::array<uint32_t, kLists> mBinCounts{};
		std::array<bool, kLists> mBinsDirty{};
		std::vector<CellChange> mCellChanges;
		std::vector<Walk> mWalks; // set up since beginWalks
		bool mBatching = false;
		// The cells holding a copy whose words came or went since the last upload: their flag 8 made again.
		std::vector<uint32_t> mCellsReworded;
		bool mCellsCleared = true;
		SceneTree::Dirty mTreeDirty;
		bool mTreeAll = true;
		// The models' voxels: their records, and where their pools hold them, appended as shapes bring new ones.
		std::unordered_map<const VoxelModel*, uint32_t> mModelIndex;
		std::vector<ModelPlace> mModels;
		std::vector<ModelRecord> mModelRecords;
		std::vector<LevelRecord> mLevelRecords;
		size_t mModelsUp = 0; // models already in the pools
		size_t mModelBricks = 0;
		size_t mModelVoxels = 0;
		// What the views told of, as far as it came back: taken by update.
		std::vector<uint32_t> mDrawnBack;
		std::vector<SceneAggregates::Wanted> mWantedBack;
		bool mBack = false;
		uint64_t mBackOn = 0;  // the frame (SFE::Pending's) whose world the walks that told it looked at
		uint64_t mCellsOn = 0; // and of what the far cells were told of last

		// Device's thread: the GPU's side.
		BufferHandle mNodes;
		size_t mNodeCapacity = 0;
		BufferHandle mItems;
		size_t mItemCapacity = 0;
		uint32_t mNodeSlots = 0;
		BufferHandle mCells;
		size_t mCellCapacity = 0;
		std::vector<CellRecord> mCellRecords; // by node
		std::vector<Held> mHeld;              // by node
		Pool mCellBricks;
		Pool mCellVoxels;
		Pool mCellSources;
		BufferHandle mShapeOfBuffer;
		size_t mShapeOfCapacity = 0;
		BufferHandle mShapeBuffer;
		size_t mShapeCapacity = 0;
		BufferHandle mPartBuffer;
		size_t mPartCapacity = 0;
		BufferHandle mModelBuffer;
		size_t mModelCapacity = 0;
		BufferHandle mLevelBuffer;
		size_t mLevelCapacity = 0;
		BufferHandle mModelBrickBuffer;
		size_t mModelBrickCapacity = 0;
		BufferHandle mModelVoxelBuffer;
		size_t mModelVoxelCapacity = 0;
		std::array<BufferHandle, kLists> mBinBuffers{};
		std::array<size_t, kLists> mBinCapacity{};
		BufferHandle mEmpty;

		// The feedback, a frame slot's: written by its frame's walks on the device (`work`), copied at the frame's end into
		// `buffer` (endFrame), read back from it as the slot comes round, before the frame's first walk empties it.
		struct Feedback {
			BufferHandle work;
			BufferHandle buffer;
			uint32_t capacity = 0; // entries of each of its two lists
			uint32_t shapes = 0;   // the shapes' words after them
			uint32_t told = 0;     // of which the walks of its frame wrote
			uint64_t frame = 0;    // the frame (SFE::Pending's) whose world they looked at
			bool written = false;
			bool copied = false;   // into `buffer`, at the end of the frame that wrote it
			size_t words() const;
		};
		std::atomic<uint64_t> mWalked{ 0 }; // the frame of the last walk recorded
		std::vector<Feedback> mFeedback;
		uint32_t mFeedbackCapacity = 4096;
		uint32_t mFeedbackShapes = 1024;
		uint64_t mUploads = 0;        // one a frame
		uint64_t mFeedbackUpload = 0; // the upload whose frame emptied its slot's feedback
		std::vector<std::unique_ptr<Check>> mChecks;

		std::unordered_map<std::string, ShaderModuleHandle> mShaders;
		DescriptorSetLayoutHandle mWalkLayout;
		DescriptorSetLayoutHandle mDrawLayout;
		DescriptorSetLayoutHandle mNeedLayout;
		PipelineHandle mNeedPipeline;
		std::vector<DescriptorSetHandle> mNeedSets; // a frame slot each
		std::vector<std::vector<uint32_t>> mNeedIds;
		PipelineHandle mClearPipeline;
		PipelineHandle mNodesPipeline;
		PipelineHandle mArgsPipeline;
		PipelineHandle mCopiesPipeline;
		PipelineHandle mBinsPipeline;
		PipelineHandle mScatterPipeline;
		PipelineHandle mBricksPipeline;

		// What the impostors and the far cells have left for the views as they want them, told to what waits for the picture:
		// each count takes in the walks' frame it last learnt from while walks are recorded, and is current once none are.
		uint64_t takesIn(uint64_t learnt) const {
			return Pending::onDevice(mWalked.load()) == Pending::kCurrent ? Pending::kCurrent : learnt;
		}
		Pending::Source mImpostorsPending{ "impostors", [this] { return mImpostors ? mImpostors->left() : size_t{ 0 }; },
			[this] { return takesIn(mImpostors ? mImpostors->leftTakesIn() : 0); } };
		Pending::Source mCellsPending{ "far cells", [this] { return mAggregates.left(); }, [this] { return takesIn(mCellsOn); } };
	};
}
