#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "mathModule/Forward.h"
#include "mathModule/Vector.h"

namespace SFE::FrustumModule {
	struct Frustum;
}

namespace SFE::Render {
	// How the scene's tree cuts space (SceneTree).
	struct SceneTreeOptions {
		// The edge of the finest cells, in world units. Everything smaller shares them, so a cell of small copies holds many
		// rather than one each: the cells a view walks stay few however small what is in them.
		float cell = 32.f;
		// Levels of cells, each's edge twice the one's under it; the top level's cells are the roots.
		uint32_t levels = 10;
	};

	// The scene's copies in a tree of cells, for a view to find the copies it takes by walking down from the roots past every
	// cell it does not take, rather than by trying every copy: the GPU's walk on the scene's buffers, and this one on the CPU
	// that it is checked against. The cells are an octree's, kept sparse: a cell is there while something below it is.
	//
	// A copy lies in the cell of its level that holds its box's centre, its level the finest whose cells are no smaller than
	// its box's longest edge (the top one for anything larger): so a cell holds copies about its size or smaller, the large
	// ones are tried early and the small ones only where a view comes near them. Every cell holds, for all the copies under
	// it, the box round them, their kinds together, the square the camera stands in when any of them is in reach and the
	// largest of them; each kept exact (no shrinking left for later), and so a cell is walked into whenever a copy under it
	// is taken (sfe_scene_cull.glsl, the rule of both walks).
	//
	// Copies are told of in batches -- a scene's whole load, or a frame's moves -- and only what they change is touched: the
	// cells they leave and enter and those above them. A copy moving inside its cell changes its own slot and the boxes above
	// it, nothing else. A cell's copies lie side by side, in a run of slots twice as long as needed at most; a run that fills
	// moves to one twice as long, one left a quarter full to one half as long, and the runs left behind are taken again by
	// cells needing that many. What changed since the last upload is told by ranges (takeDirty).
	//
	// The copies' ids are the owner's, small and dense (a vector by id holds where each is). Main thread, one at a time.
	class SceneTree {
	public:
		static constexpr uint32_t kNone = UINT32_MAX;
		// The shortest run of slots a cell's copies get.
		static constexpr uint32_t kLeastSlots = 4;

		// A copy as the owner tells of it.
		struct Item {
			// Its box in the world: everything it draws as it stands now. A coordinate past 1e30 (or not a number) is
			// taken as 1e30, so such a box is seen from everywhere.
			Math::Vec3 lo{ 0.f };
			Math::Vec3 hi{ 0.f };
			// Where its reach is measured from across the ground (x, z), and the reach: drawn while the camera is no
			// farther; 0 at any distance.
			Math::Vec2 origin{ 0.f };
			float reach = 0.f;
			// The kinds it is drawn into (the owner's lists), each a bit: a view takes it when it draws any of them.
			uint32_t mask = ~0u;
		};

		// The layout the GPU's walk reads, std430: a cell of the tree. A cell freed and not taken again has level kNone.
		struct NodeRecord {
			float lo[3]{};           // the box round everything under it, a little larger (none smaller than a copy's)
			uint32_t firstItem = 0;  // its own copies: items()[firstItem, firstItem + itemCount)
			float hi[3]{};
			uint32_t itemCount = 0;
			float reach[4]{};        // least x, least z, most x, most z: where the camera is when anything under it is in reach
			uint32_t mask = 0;       // the kinds of everything under it, together
			float largest = 0.f;     // the radius of the largest thing under it (sfeSceneRadius)
			uint32_t level = kNone;
			uint32_t parent = kNone; // the cell a level over it; kNone for a root
			uint32_t children[8]{ kNone, kNone, kNone, kNone, kNone, kNone, kNone, kNone }; // the eight cells a level under it, kNone where none is
		};
		static_assert(sizeof(NodeRecord) == 96);
		// A copy in its cell's run; a slot no cell holds has object kNone.
		struct ItemRecord {
			float lo[3]{};
			uint32_t object = kNone;
			float hi[3]{};
			uint32_t mask = 0;
		};
		static_assert(sizeof(ItemRecord) == 32);

		// What a view takes: what the GPU's cull is given for it.
		struct View {
			// Planes (xyz the normal pointing in, w the distance: inside where n.p + w >= 0), all of which a box must
			// not lie wholly outside; or spheres (xyz the centre, w the radius), any of which it must touch.
			bool spheres = false;
			uint32_t shapeCount = 0;
			std::array<Math::Vec4, 16> shapes{};
			// The kinds it draws.
			uint32_t mask = ~0u;
			// Where reach is measured to: the player's camera, across the ground (x, z).
			Math::Vec2 from{ 0.f };
			// A shadow map's texels a metre, and the fewest a thing has to span to be drawn into it; 0 for other views.
			float texelsPerMetre = 0.f;
			float minTexels = 0.f;
			// The camera's views: the eye, its screen's pixels a unit one unit away, and the fewest pixels across a thing has
			// to span to be drawn (sfeSceneSeenAcross); leastPixels 0 for other views, which take any size.
			Math::Vec3 eye{ 0.f };
			float pixelsPerUnit = 0.f;
			float leastPixels = 0.f;

			// A frustum's six planes, in the order the scene's cull takes them.
			static View of(const FrustumModule::Frustum& frustum);
		};
		struct WalkStats {
			size_t nodes = 0;       // cells tried
			size_t nodesTaken = 0;  // walked into
			size_t items = 0;       // copies tried
			size_t itemsTaken = 0;
		};
		// The slots changed since the last call, as ranges [first, last), sorted; and whether the roots changed.
		struct Dirty {
			std::vector<std::pair<uint32_t, uint32_t>> nodes;
			std::vector<std::pair<uint32_t, uint32_t>> items;
			bool roots = false;
		};

		explicit SceneTree(const SceneTreeOptions& options = {});

		// Each of `objects` put in, or changed, as `items` says (the two side by side). An object told of twice in a batch
		// stands as the last says.
		void set(std::span<const uint32_t> objects, std::span<const Item> items);
		// Each of `objects` taken out; one not in is passed over.
		void remove(std::span<const uint32_t> objects);
		void clear();

		bool contains(uint32_t object) const { return object < mWhere.size() && mWhere[object].node != kNone; }
		size_t size() const { return mSize; }
		const SceneTreeOptions& options() const { return mOptions; }

		// What the GPU reads: the cells (some freed: level kNone), the copies' slots, and the cells of the top level.
		const std::vector<NodeRecord>& nodes() const { return mNodes; }
		const std::vector<ItemRecord>& items() const { return mItems; }
		const std::vector<uint32_t>& roots() const { return mRoots; }
		Dirty takeDirty();

		// The objects `view` takes, appended to `objects` in the order the walk finds them.
		void walk(const View& view, std::vector<uint32_t>& objects, WalkStats* stats = nullptr) const;
		// Whether `view` takes a copy told of as `item`: the rule the walk applies to each copy it reaches, for trying
		// every copy against it.
		static bool takes(const View& view, const Item& item);
		// Whether `view` walks into a cell: the rule the walk applies to each cell it reaches.
		static bool cellTaken(const View& view, const NodeRecord& record);

		// The cell `object` lies in; kNone for one not in.
		uint32_t nodeOf(uint32_t object) const { return contains(object) ? mWhere[object].node : kNone; }
		// The cell a level over `node`; kNone for a root or a cell not there.
		uint32_t parentOf(uint32_t node) const { return node < mInfo.size() ? mInfo[node].parent : kNone; }
		// Whether everything holds together as said above, each cell's aggregate exact; `why` says what does not.
		bool validate(std::string* why = nullptr) const;

	private:
		struct Key {
			int32_t x = 0;
			int32_t y = 0;
			int32_t z = 0;
			uint32_t level = 0;
			bool operator==(const Key&) const = default;
		};
		struct KeyHash {
			size_t operator()(const Key& key) const;
		};
		// What a cell's own copies hold, kept as they come and go rather than measured again each time one does: their box,
		// the square round the reaches of those that have one and how many have none, the largest and how many are that
		// large, how many are drawn into each kind. One that leaves, or moves in from, where it stood at an edge of them
		// makes it stale: measured again from the copies in the cell, the one way a change costs as many as it holds.
		struct Own {
			float lo[3];
			float hi[3];
			float reach[4];
			uint32_t anywhere;
			float largest;
			uint32_t largestCount;
			std::array<uint32_t, 32> kinds;
			bool stale;
			bool operator==(const Own&) const = default;
		};
		struct Node {
			Key key;
			uint32_t parent = kNone;
			uint32_t capacity = 0; // its run of slots; 0 none
			bool queued = false;   // in mQueued, to be measured again
			Own own;
		};
		struct Reach {
			float x = 0.f;
			float z = 0.f;
			float reach = 0.f;
		};
		struct Where {
			uint32_t node = kNone;
			uint32_t slot = 0;
		};
		// What a cell holds for everything under it (NodeRecord's lo, hi, reach, mask, largest).
		struct Aggregate {
			float lo[3];
			float hi[3];
			float reach[4];
			uint32_t mask;
			float largest;
			bool operator==(const Aggregate&) const = default;
		};

		static Item sane(const Item& item);
		static bool boxSeen(const View& view, const float lo[3], const float hi[3]);
		// Whether something of `radius` in the box lo..hi spans the view's least pixels from the box's nearest point.
		static bool seenAcross(const View& view, float radius, const float lo[3], const float hi[3]);
		static bool itemTaken(const View& view, const ItemRecord& record, const Reach& reach);
		uint32_t levelOf(float edge) const;
		float edgeOf(uint32_t level) const;
		Key keyOf(const ItemRecord& record) const;
		static uint32_t slotOf(const Key& key);
		uint32_t nodeAt(const Key& key);
		void removeNode(uint32_t node);
		void queue(uint32_t node);
		uint32_t allocate(uint32_t capacity);
		void release(uint32_t first, uint32_t capacity);
		void moveRun(uint32_t node, uint32_t capacity);
		void removeAt(uint32_t object);
		static Own emptyOwn();
		static void ownTake(Own& own, const ItemRecord& record, const Reach& reach);
		static void ownDrop(Own& own, const ItemRecord& record, const Reach& reach);
		Own ownOf(uint32_t node) const;
		// What the cell holds for everything under it: from its own copies' measure, and its children's.
		Aggregate combined(const Own& own, uint32_t node) const;
		// The same with its own copies measured again, for validate.
		Aggregate measuredOf(uint32_t node) const;
		void refit();
		void dirtyNode(uint32_t node) { mDirtyNodes.emplace_back(node, node + 1); }
		void dirtyItems(uint32_t first, uint32_t last) { mDirtyItems.emplace_back(first, last); }

		SceneTreeOptions mOptions;
		std::vector<NodeRecord> mNodes;
		std::vector<Node> mInfo;          // by node, beside mNodes
		std::vector<uint32_t> mFreeNodes;
		std::unordered_map<Key, uint32_t, KeyHash> mByKey;
		std::vector<uint32_t> mRoots;
		std::vector<ItemRecord> mItems;
		std::vector<Reach> mReach;        // by slot, beside mItems
		std::vector<std::vector<uint32_t>> mFreeRuns; // runs left behind, by length: kLeastSlots << i
		std::vector<Where> mWhere;        // by object
		std::vector<uint32_t> mStamp;     // by object: the last batch that told of it (set)
		uint32_t mBatch = 0;
		size_t mSize = 0;
		std::vector<std::vector<uint32_t>> mQueued; // by level: cells to measure again
		std::vector<std::pair<uint32_t, uint32_t>> mDirtyNodes;
		std::vector<std::pair<uint32_t, uint32_t>> mDirtyItems;
		bool mRootsDirty = false;
	};
}
