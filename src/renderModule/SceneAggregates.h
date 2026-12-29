#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "SceneTree.h"
#include "assetsModule/modelModule/VoxelModel.h"
#include "core/Paged.h"
#include "mathModule/Forward.h"

namespace SFE::Render {
	struct SceneAggregateOptions {
		// A cell's edge in voxels: its aggregate's voxels are its edge over this, so a cell a level up has voxels twice as
		// large, and stands in from twice as far.
		uint32_t voxels = 64;
		// Squares along a voxel's side the light through it is gathered in, this many by this many: copies side by side
		// across a voxel are told from copies one behind another, so a wall of them stays a wall.
		uint32_t samples = 4;
		// The most the aggregates hold, in bytes: past it those drawn longest ago are let go of -- never one drawn or made
		// in the frame last told of (SceneAggregates::frame) --, each made again when a view wants it back. 0: no limit.
		size_t budget = size_t{ 512 } << 20;
	};

	// The finest voxels a model is made with for the cells of a tree of `tree` and `options` (VoxelModelOptions::finest):
	// half the voxel of its finest cells, as a cell takes its copies' voxels at half its own.
	float modelVoxelsForCells(const SceneTreeOptions& tree, const SceneAggregateOptions& options);

	// One cell's aggregate: everything under it -- its own copies and its cells' --, as voxels of one size in the world, made
	// from the voxels of their models (VoxelModel).
	struct CellAggregate {
		// Why it does not stand in for what is under it, when it does not: a copy of its own is drawn only within a reach
		// (put such copies in a tree of their own) or has no voxels, or such a copy lies in a cell under it.
		enum class Missing : uint8_t { None, Reach, Voxels, Below };
		Missing missing = Missing::None;
		float edge = 0.f;   // a voxel's edge, world units
		float error = 0.f;  // what it errs by: its edge, or the coarsest of the copies' voxels it was made from
		float origin[3]{};  // the low corner of voxel (0, 0, 0), a multiple of the edge
		uint32_t dims[3]{};
		uint32_t kinds = 0; // the kinds every copy under it is drawn into
		uint32_t copies = 0; // how many it stands for
		std::vector<VoxelBrick> bricks;
		std::vector<Voxel> voxels;
		std::vector<uint32_t> sources; // the copies' objects its voxels are most of (Voxel::source); 65535 for one past them
		float buildMs = 0.f;

		bool stands() const { return missing == Missing::None; }
		size_t bytes() const { return bricks.size() * sizeof(VoxelBrick) + voxels.size() * sizeof(Voxel) + sources.size() * sizeof(uint32_t); }
	};

	// The scene's tree (SceneTree) with each cell's aggregate, the far representation of everything under it: a view's walk
	// stops at the first cell whose aggregate shows within the screen's error and draws that in place of all under it, so
	// however many copies lie far off, a view draws a few cells of them (sfe_scene_cull.glsl's sfeSceneStandsIn).
	//
	// A cell's aggregate is made from the voxels of every copy under it -- each copy's model at its coarsest level no
	// larger than half the cell's voxel, finer than a copy is drawn at by itself where it takes that --, never from the
	// aggregates of the cells under it: voxels made of voxels lose a little at every level, a wall's corners first. The
	// light each piece stops is laid on the squares of the voxel's sides it covers, one piece behind another stopping what
	// the first let through, so copies tiling a wall stay a wall and a wood stays as see-through as its trees are.
	//
	// A model's levels go down to half the finest cell's voxel in its own units (modelVoxelsForCells), which a copy
	// stretched past its size does not reach: one such copy would make every cell over it err by more than its voxels. A
	// model whose copies are stretched past what its levels hold is made finer for the cells on the workers, down to half
	// the finest cell's voxel at its largest stretch (VoxelModel::finer), once for all its copies and again only when one
	// is stretched further still; no cell is made meanwhile, and the cells over its copies are made again with it.
	//
	// Aggregates are made for the cells views want, not for every cell: a crown of trees is a volume of voxels, and a
	// forest's every cell would not fit. A view's walk tells the cells it would have stopped at had they their aggregates
	// (walk's `wanted`: the first on each way down that shows within the threshold as it is known to err -- by what it erred
	// by when last made as it is now, else by its voxels' edge, the least it can), and a frame told of them (frame) has them
	// made on the background workers, the nearest first (start, collect); the walk meanwhile goes on down past them to the
	// cells and copies under them. What the aggregates hold is kept within a budget, those drawn longest ago let go of; a
	// cell let go of keeps what it erred by, so a view wants it again only where it would stand in.
	//
	// A change to a copy -- put in, moved, taken out, its shape changed -- lets go of the aggregates of its cell and every
	// cell over it at once: the walk goes down past them to the cells under them and the copies themselves, so what is
	// drawn is always as the copies are, never a ghost of where they were nor two of one, until a view wants them made
	// again. One changed while it was being made is not put in, and is made again if still wanted.
	//
	// The tree is the aggregates' own: it starts empty and is changed only through this, every copy told of with its
	// shape. Main thread, as the tree.
	class SceneAggregates {
	public:
		// A copy's shape: its model's voxels, null for none (the cells over it do not stand in).
		using Voxels = std::shared_ptr<const VoxelModel>;
		// Where a copy in the tree stands. That is its owner's to keep, once for everyone who needs it, and is asked for as
		// the copy is told of (set) and as a cell over it is made; the owner tells of the copy again as it changes.
		using PlaceOf = std::function<Math::Mat4(uint32_t object)>;
		// A view as the walk takes it: what the tree's walk takes, and how its errors show -- the eye, the unit axis it looks
		// along, the pixels a unit shows as a unit deep (a shadow map's texels a unit, with perspective false), the near
		// plane -- and the pixels an error may show as; and the most the largest copy under a cell may show as for the cell
		// to stand in (sfeSceneStandsIn), by default any.
		struct View {
			SceneTree::View cull;
			Math::Vec3 eye{ 0.f };
			Math::Vec3 forward{ 0.f, 0.f, -1.f };
			float pixelsPerUnit = 1.f;
			bool perspective = true;
			float nearPlane = 0.1f;
			float threshold = 1.f;
			float copyPixels = 3.0e38f;
		};
		struct WalkStats {
			size_t nodes = 0;       // cells tried
			size_t nodesTaken = 0;  // walked into, or drawn
			size_t items = 0;       // copies tried
			size_t itemsTaken = 0;
			size_t cells = 0;       // drawn as their aggregates
			size_t wanted = 0;      // wanted made
		};
		// A cell a view would have stopped at had it its aggregate, and how deep its nearest point lies: the nearest are
		// made first.
		struct Wanted {
			uint32_t node = 0;
			float depth = 0.f;
		};

		SceneAggregates(SceneTree& tree, PlaceOf placeOf, const SceneAggregateOptions& options = {});
		~SceneAggregates();
		SceneAggregates(const SceneAggregates&) = delete;
		SceneAggregates& operator=(const SceneAggregates&) = delete;

		// As SceneTree::set, each object with its shape beside its item.
		void set(std::span<const uint32_t> objects, std::span<const SceneTree::Item> items, std::span<const Voxels> voxels);
		void remove(std::span<const uint32_t> objects);
		void clear();

		// A frame's walks told of: the cells they drew are kept, and while the aggregates are past their budget those drawn
		// longest ago let go of; the cells they wanted are the ones made next, the nearest first, in place of those wanted
		// before.
		void frame(std::span<const uint32_t> drawn, std::span<const Wanted> wanted);
		// Every cell wanted, the finest first: what a measure or a check does to have them all.
		void wantAll();
		// Up to `most` of the cells wanted and not made as they are now set to be made on the background workers.
		void start(size_t most = SIZE_MAX);
		// The aggregates made since, each put in its cell unless the cell changed meanwhile; then what is past the budget
		// let go of. How many were put in.
		size_t collect();
		// Every cell wanted made, waiting for them: what a load does before it shows. How many were made.
		size_t build();
		// Cells wanted and not made as they are now.
		size_t waiting() const;
		size_t building() const { return mBuilding.size(); }
		// Models being made finer for the cells.
		size_t modelsBuilding() const { return mModelBuilding.size(); }
		// The cells wanted and not made as they are now, and the models being made finer for them: what is left for the
		// views as they want them (SceneCopies tells it to what waits for the picture).
		size_t left() const { return waiting() + mModelBuilding.size(); }
		// The voxels the cells take of a model the copies are of: those it was made finer with for them, else its own.
		std::shared_ptr<const VoxelModel> cellVoxelsOf(const std::shared_ptr<const VoxelModel>& voxels) const;

		// Whether a cell's aggregate is as everything under it is now.
		bool current(uint32_t node) const;
		// What is known of a cell as everything under it is now: what its aggregate errs by and the kinds of every copy under
		// it, and whether it stands in, when it was made as it is now (held still or let go of since); else unknown.
		struct Known {
			bool known = false;
			float error = 0.f;
			uint32_t kinds = 0;
			bool stands = false;
		};
		Known knownOf(uint32_t node) const;
		// The cells whose aggregate was put in or let go of, or whose known error changed, since the last call, ascending: what
		// a copy of them elsewhere (the GPU's) takes again. Every cell after clear().
		std::vector<uint32_t> takeChanged();
		// Whether clear() was called since the last takeChanged.
		bool clearedSinceTaken() const { return mCleared; }
		// Its aggregate when current, standing in or not; null when not.
		const CellAggregate* aggregateOf(uint32_t node) const;
		// The same, held: for a copy of it elsewhere (the GPU's) to keep while it is used, past its being let go of here.
		std::shared_ptr<const CellAggregate> heldOf(uint32_t node) const;

		// What `view` draws: the copies it takes one by one, appended to `copies`, and the cells it draws as their
		// aggregates, appended to `cells` -- every copy the tree's walk takes either in `copies` or under one of `cells`,
		// once --; and the cells it would have stopped at had they their aggregates, appended to `wanted`.
		void walk(const View& view, std::vector<uint32_t>& copies, std::vector<uint32_t>& cells, std::vector<Wanted>* wanted = nullptr,
			WalkStats* stats = nullptr) const;
		// Which of a copy's voxel levels `view` draws it at by itself (sfe_voxel.glsl's sfeVoxelLevel), none finer than its
		// model's `alone`: its model's count of levels when by its triangles, and for a copy with no voxels.
		uint32_t levelOf(const View& view, uint32_t object) const;
		// The pixels `length` on a copy's model (in its units, its transform's largest scale on them) shows as at its box's
		// nearest depth from `view` (the walk's measure, sfe_scene_walk.glsl's sfeTreePixels); 0 for an object not in it.
		float pixelsOf(const View& view, uint32_t object, float length) const;

		const SceneTree& tree() const { return mTree; }
		const SceneAggregateOptions& options() const { return mOptions; }
		// What the aggregates hold, bytes.
		size_t bytes() const { return mBytes; }
		// Whether each aggregate held is current and is what its cell holds -- its copies, its kinds, its error no less than
		// its edge or its cells', its standing in --, no freed cell keeps one, and what they hold is counted right and within
		// the budget but for what the last frame drew and made.
		bool validate(std::string* why = nullptr) const;

	private:
		struct NodeState {
			uint64_t version = 1;  // raised by every change under it
			uint64_t built = 0;    // the version its aggregate was made at
			std::shared_ptr<const CellAggregate> aggregate; // held only while current
			uint64_t measured = 0; // the version `error`, `kinds` and `stands` were last made at, kept when the aggregate is let go of
			float error = 0.f;
			uint32_t kinds = 0;
			bool stands = false;
			uint64_t drawn = 0;    // the frame it was last drawn or made in
			bool building = false;
		};
		// A model the copies are of.
		struct ModelState {
			std::shared_ptr<const VoxelModel> made;  // as the copies give it
			std::shared_ptr<const VoxelModel> finer; // made finer for the cells, null while none is
			size_t copies = 0;
			float stretch = 0.f;  // the largest of its copies' since it had none
			float asked = 0.f;    // the finest asked of it, in its units: none as fine is asked again
			bool building = false;
		};
		struct Job;
		struct Building;
		struct ModelBuilding;

		void grow();
		// The copy's model as told of, or null, and counted out as it goes; the copy's told of as `voxels`, and counted in.
		void dropModel(uint32_t object);
		void takeModel(uint32_t object, const Voxels& voxels);
		// A copy's voxels as it was told of them and as the cells take them (cellVoxelsOf); null for none.
		const VoxelModel* voxelsOf(uint32_t object) const;
		Voxels cellVoxelsOf(uint32_t object) const;
		bool wantsFiner(const ModelState& model) const;
		void touch(uint32_t node);
		void letGo(NodeState& state);
		void changed(uint32_t node) { mChanged.push_back(node); }
		void keepToBudget();
		float cellEdge(uint32_t level) const;

		SceneTree& mTree;
		SceneAggregateOptions mOptions;
		PlaceOf mPlaceOf;
		// By object, the model it is of, which mModels holds while a copy is of it: none for one with no voxels. Its box, its
		// reach and its kinds are the tree's to say.
		Paged<const VoxelModel*> mModelOf;
		std::vector<NodeState> mStates;    // by node
		std::vector<uint64_t> mStamp;      // by node: the batch that last touched it
		uint64_t mBatch = 0;
		uint64_t mFrame = 1;
		size_t mBytes = 0;
		std::vector<Wanted> mWanted;       // the nearest first
		std::vector<std::unique_ptr<Building>> mBuilding;
		std::unordered_map<const VoxelModel*, ModelState> mModels;
		std::vector<std::unique_ptr<ModelBuilding>> mModelBuilding;
		std::vector<uint32_t> mChanged;    // takeChanged's, unsorted
		bool mCleared = false;
	};
}
