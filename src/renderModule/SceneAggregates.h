#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "SceneTree.h"
#include "assetsModule/modelModule/VoxelModel.h"
#include "mathModule/Forward.h"

namespace SFE::Render {
	struct SceneAggregateOptions {
		// A cell's edge in voxels: its aggregate's voxels are its edge over this, so a cell a level up has voxels twice as
		// large, and stands in from twice as far.
		uint32_t voxels = 64;
		// Squares along a voxel's side the light through it is gathered in, this many by this many: copies side by side
		// across a voxel are told from copies one behind another, so a wall of them stays a wall.
		uint32_t samples = 4;
	};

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
	// larger than half the cell's voxel --, never from the aggregates of the cells under it: voxels made of voxels lose a
	// little at every level, a wall's corners first. The light each piece stops is laid on the squares of the voxel's sides
	// it covers, one piece behind another stopping what the first let through, so copies tiling a wall stay a wall and a
	// wood stays as see-through as its trees are.
	//
	// A change to a copy -- put in, moved, taken out, its shape changed -- makes the aggregates of its cell and every cell
	// over it stale at once: the walk goes down past a stale cell as if it had none, to the cells under it and the copies
	// themselves, so what is drawn is always as the copies are, never a ghost of where they were nor two of one. The stale
	// cells are made again on the background workers, the finest first (start, collect); one changed again while it was
	// being made is made again.
	//
	// The tree is the aggregates' own: it starts empty and is changed only through this, every copy told of with its
	// shape. Main thread, as the tree.
	class SceneAggregates {
	public:
		// A copy's shape: its model's voxels (null for none: the cells over it do not stand in) and where they are.
		struct Source {
			std::shared_ptr<const VoxelModel> voxels;
			Math::Mat4 transform{ 1.f };
		};
		// A view as the walk takes it: what the tree's walk takes, and how its errors show -- the eye, the unit axis it looks
		// along, the pixels a unit shows as a unit deep (a shadow map's texels a unit, with perspective false), the near
		// plane -- and the pixels an error may show as.
		struct View {
			SceneTree::View cull;
			Math::Vec3 eye{ 0.f };
			Math::Vec3 forward{ 0.f, 0.f, -1.f };
			float pixelsPerUnit = 1.f;
			bool perspective = true;
			float nearPlane = 0.1f;
			float threshold = 1.f;
		};
		struct WalkStats {
			size_t nodes = 0;       // cells tried
			size_t nodesTaken = 0;  // walked into, or drawn
			size_t items = 0;       // copies tried
			size_t itemsTaken = 0;
			size_t cells = 0;       // drawn as their aggregates
		};

		explicit SceneAggregates(SceneTree& tree, const SceneAggregateOptions& options = {});
		~SceneAggregates();
		SceneAggregates(const SceneAggregates&) = delete;
		SceneAggregates& operator=(const SceneAggregates&) = delete;

		// As SceneTree::set, each object with its shape beside its item.
		void set(std::span<const uint32_t> objects, std::span<const SceneTree::Item> items, std::span<const Source> sources);
		void remove(std::span<const uint32_t> objects);
		void clear();

		// Up to `most` stale cells whose cells under them are done set to be made on the background workers.
		void start(size_t most = SIZE_MAX);
		// The aggregates made since, each put in its cell unless the cell changed meanwhile. How many were put in.
		size_t collect();
		// Every stale cell made, waiting for them: what a load does before it shows. How many were made.
		size_t build();
		size_t stale() const;
		size_t building() const { return mBuilding.size(); }

		// Whether a cell's aggregate is as everything under it is now.
		bool current(uint32_t node) const;
		// Its aggregate when current, standing in or not; null when not.
		const CellAggregate* aggregateOf(uint32_t node) const;

		// What `view` draws: the copies it takes one by one, appended to `copies`, and the cells it draws as their
		// aggregates, appended to `cells` -- every copy the tree's walk takes either in `copies` or under one of `cells`, once.
		void walk(const View& view, std::vector<uint32_t>& copies, std::vector<uint32_t>& cells, WalkStats* stats = nullptr) const;
		// Which of a copy's voxel levels `view` draws it at (sfe_voxel.glsl's sfeVoxelLevel): its model's count of levels
		// when by its triangles, and for a copy with no voxels.
		uint32_t levelOf(const View& view, uint32_t object) const;

		const SceneTree& tree() const { return mTree; }
		const SceneAggregateOptions& options() const { return mOptions; }
		// What the aggregates hold, bytes.
		size_t bytes() const;
		// Whether each current aggregate is what its cell holds -- its copies, its kinds, its error no less than its edge or
		// its cells', its standing in --, no freed cell keeps one, and every cell not current is waiting or being made.
		bool validate(std::string* why = nullptr) const;

	private:
		struct Copy {
			SceneTree::Item item;
			Source source;
		};
		struct NodeState {
			uint64_t version = 1;  // raised by every change under it
			uint64_t built = 0;    // the version its aggregate was made at
			std::shared_ptr<const CellAggregate> aggregate;
			bool building = false;
			bool listed = false;   // in mStale
		};
		struct Job;
		struct Building;

		void grow();
		void touch(uint32_t node);
		float cellEdge(uint32_t level) const;

		SceneTree& mTree;
		SceneAggregateOptions mOptions;
		std::vector<Copy> mCopies;         // by object
		std::vector<NodeState> mStates;    // by node
		std::vector<uint64_t> mStamp;      // by node: the batch that last touched it
		uint64_t mBatch = 0;
		std::vector<uint32_t> mStale;
		std::vector<std::unique_ptr<Building>> mBuilding;
	};
}
