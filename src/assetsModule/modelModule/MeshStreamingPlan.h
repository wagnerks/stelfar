#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "assetsModule/StreamingFit.h"

// What streaming a chain of levels of detail rests on, apart from the device, the files and the scene, so each is tried on
// its own (the engine's tests): the order its vertices are laid in, the ranges of the shared buffers given out and taken
// back, and the rule of which level each chain holds within a budget (MeshStreaming.h, MeshVaoRegistry).
namespace SFE::MeshStreaming {
	// The most levels a chain has: the full mesh and kSfeMeshLodErrors coarser ones.
	constexpr uint32_t kMostLevels = 7;

	// The order a chain's vertices are laid in on the device: those its coarsest level uses first, then those each finer
	// level adds, the full mesh's last, each run in the order its level first uses them (as the vertex fetch takes them
	// best). Any level is then the start of the array and its own indices, and holding a finer level is holding more of the
	// start.
	struct LevelOrder {
		static constexpr uint32_t kUnplaced = UINT32_MAX;
		std::vector<uint32_t> vertices; // the mesh's vertex at each place; one no level uses has none
		std::vector<uint32_t> places;   // each of the mesh's vertices' place, kUnplaced for one no level uses
		std::vector<uint32_t> prefix;   // by level, the full mesh's first: the places from the start its indices reach
	};
	// `levels` the chain's index lists, the full mesh's first, coarser after. An index past `vertexCount` is no vertex's.
	LevelOrder levelOrder(const std::vector<const std::vector<uint32_t>*>& levels, size_t vertexCount);
	// `indices` as they read in that order: an index no place has (past the mesh's vertices) reads the first.
	void remap(const LevelOrder& order, const std::vector<uint32_t>& indices, std::vector<uint32_t>& out);

	// The units of one buffer (vertices, indices) given out as ranges and taken back: the free range that fits best given
	// out first, from its start; a range taken back joined to the free ones either side of it. Any part of a range given out
	// may be taken back on its own -- the end of a chain's piece, as it lets go of its finer levels.
	class FreeRanges {
	public:
		static constexpr uint64_t kNone = UINT64_MAX;
		// `count` units from `first` free: the buffer's at the start, what it was made larger by, and what was given out and
		// is taken back. False where any of it is free already (given back twice): nothing is changed.
		bool give(uint64_t first, uint64_t count);
		// A range of `count` units: its first, kNone where no free range is that long (nothing given out).
		uint64_t take(uint64_t count);
		// The same from the free range nearest the start that is that long: what is never let go of kept low, so the end of the
		// buffer can be made free again.
		uint64_t takeFirst(uint64_t count);
		// The `count` units from `first` given out where all of them are free (a piece grown where it ends): false, nothing
		// given out, where any is not.
		bool takeAt(uint64_t first, uint64_t count);
		uint64_t free() const { return mFree; }
		uint64_t largest() const;
		// The length of the free range that ends at `end` (the buffer's end): 0 where none does.
		uint64_t endingAt(uint64_t end) const;
		// The free ranges, as many as there are pieces between the ranges given out.
		size_t pieces() const { return mByFirst.size(); }
		// The free ranges by their first unit: first -> count.
		const std::map<uint64_t, uint64_t>& ranges() const { return mByFirst; }
		// And by their length, the shortest first, of those alike the nearest the start: (count, first).
		const std::set<std::pair<uint64_t, uint64_t>>& byCount() const { return mByCount; }

	private:
		void insert(uint64_t first, uint64_t count);
		void erase(std::map<uint64_t, uint64_t>::iterator it);
		std::map<uint64_t, uint64_t> mByFirst;       // first -> count
		// (count, first): any range found and let go of at once, however many are as long.
		std::set<std::pair<uint64_t, uint64_t>> mByCount;
		uint64_t mFree = 0;
	};

	// Units of a buffer moved into another: `count` from `from` to `to`.
	struct Run {
		uint64_t from = 0;
		uint64_t to = 0;
		uint64_t count = 0;
	};
	// A range of a buffer given out that may be moved to another place: a chain's piece no change is on its way to.
	struct Piece {
		uint64_t first = 0;
		uint64_t count = 0;
	};
	// A stretch of a buffer made free by moving the pieces in it elsewhere: where no free range is as long as is asked though
	// all of them together are, the buffer is not laid again whole -- a few pieces are moved.
	struct Clearing {
		uint64_t first = FreeRanges::kNone; // the stretch, kNone where none can be made free
		uint64_t count = 0;
		std::vector<size_t> moved;  // the pieces to move out of it, by their place among those given, the largest first
		std::vector<uint64_t> to;   // and where each goes, outside it
		uint64_t units = 0;         // the units moved
	};
	// The stretch of at least `count` units -- whole free ranges and pieces lying back to back -- whose pieces hold the fewest
	// units and fit in the free ranges outside it, each the best fit in turn, the largest first; the nearest the buffer's start
	// of those alike. `pieces` the ranges given out that may be moved, in any order: a unit neither free nor in one (what is
	// put up for good, what was let go of and is still read, what a change on its way writes) parts the stretches.
	Clearing clearing(const FreeRanges& free, const std::vector<Piece>& pieces, uint64_t count);
	// A buffer laid again as it is made anew, larger or smaller: the ranges that stay where they are (`fixed`, none
	// overlapping), and the pieces of `sizes` laid around them, the largest first, each in the free range nearest the start
	// it fits, so what is free is left at the end. The room `want` at least, and long enough for them all and a free range
	// of `ask` after the last.
	struct Laid {
		uint64_t room = 0;
		std::vector<uint64_t> at; // by piece, where it goes
		FreeRanges free;          // the rest of the room
	};
	Laid layAgain(const std::vector<Piece>& fixed, const std::vector<uint64_t>& sizes, uint64_t want, uint64_t ask);

	// The camera's pixels the scene's rule picks levels by (GraphicsSettings::lodPixels and lodLostPixels, sfe_lod.glsl):
	// what a coarser level may change, and the widest piece it may have lost, on a screen 1080 lines high.
	struct Screen {
		float lodPixels = 2.f;
		float lodLostPixels = 1.f;
	};

	// A chain as the plan sees it: its levels, what holding each takes, and what the screen asks of it.
	struct Chain {
		uint32_t levels = 1;
		// What holding its coarsest level alone takes.
		uint64_t root = 0;
		// What holding it from each level on takes past its coarsest (0 for that one).
		std::array<uint64_t, kMostLevels> bytes{};
		// Levels 1 on: how far each strays from the full mesh, and the widest piece of it each has none of left, shares of
		// its extent (GpuMesh::lodErrors, lodLost).
		std::array<float, kMostLevels - 1> errors{};
		std::array<float, kMostLevels - 1> lost{};
		// The most pixels across any of its copies covers (twice its radius on the screen sfe_lod.glsl counts by), at the
		// nearest any stands in every direction, less the lead: 0 where none asks. And the same of the copies drawn on the
		// last frame.
		float need = 0.f;
		float seen = 0.f;
		// The finest level held now; `levels` where it holds none, not even its coarsest.
		uint32_t held = 0;
		// The finest level something drawing it by itself holds it at whatever is asked (Held); kMostLevels for none.
		uint32_t pinned = kMostLevels;
		// When all the levels held were last asked for, on the caller's clock (seconds) -- a chain none asks for asks for
		// none of them.
		double wanted = 0.0;
		// When a copy last asked for its triangles at all, or something held it: on the same clock.
		double asked = 0.0;
		// Whether a copy asks for its triangles now (a copy drawn by a far form of its own asks for none, scene_need.cs), or
		// something holds it: its coarsest level is never let go of then.
		bool askedNow() const { return need > 0.f || seen > 0.f || pinned < kMostLevels; }
	};

	// What a copy that asks for its full level whatever its size asks for, as its pixels (gpu_need.cs: the glass, the
	// ground within the square drawn dense, which the culls draw whole). Not "very large": a chain whose coarser levels
	// stray by nothing (flat ground's) is drawn at its coarsest by any finite pixels.
	constexpr float kWholePixels = 3.0e38f;

	// The level the scene's culls draw a copy covering `pixels` across at (sfe_lod.glsl's sfeLodLevel, sfeLodAllowed of
	// the screen's pixels): the coarsest whose error and loss are within them. 0 pixels: the coarsest; kWholePixels: the
	// full level.
	uint32_t levelFor(const Chain& chain, float pixels, Screen screen);

	// The shares of the copies' pixels the levels are held for, so that what all ask for fits the budget: `unseen` of what
	// all copies ask for, `seen` of what those drawn on the last frame do. The unseen give way first, down to nothing (every
	// chain at what its seen copies ask, its coarsest where none is seen), and only then the seen: each chain a level
	// coarser as soon as its copies, scaled so, are small enough for it -- the same error on screen for all. Both 1: every
	// need whole.
	using Fit = AssetsModule::Streaming::Fit;
	// The level to hold `chain` at: the finer of what its copies ask at `fit.unseen` of their pixels and its seen ones at
	// `fit.seen` of theirs, and its pinned level; `levels`, none, where nothing asks for it (Chain::askedNow).
	uint32_t wantedLevel(const Chain& chain, Fit fit, Screen screen);

	struct PlanSettings {
		uint64_t budget = 0;       // what the chains may hold together, their coarsest levels with the finer ones
		double keepSeconds = 30.0; // levels no longer asked for kept this long while there is room for them
		// The shares raised only as far as what that asks for fits in this share of the budget, so the levels do not go
		// back and forth on the budget's edge.
		float lowerAt = 0.9f;
		Screen screen;
	};

	struct Change {
		size_t chain = 0;   // its index among those planned
		uint32_t level = 0; // the finest level it is to hold
	};

	struct Plan {
		// The shares of the pixels held for so that what they all ask for fits the budget.
		Fit fit;
		// The bytes all of them ask for at those, the pinned at their level.
		uint64_t asked = 0;
		// And at the least: the coarsest levels of those asked for, the pinned at their level.
		uint64_t least = 0;
		// The bytes they hold now.
		uint64_t held = 0;
		// Once it is made: the bytes of the coarsest levels kept, and how many chains hold none.
		uint64_t roots = 0;
		size_t bare = 0;
		// The coarsest levels of the chains asked for and what the pinned hold are past the budget alone: they are held all
		// the same, every other level and chain let go of.
		bool over = false;
		// What to make: levels let go of first, which makes room, the longest unasked first, a chain's coarsest after every
		// finer level; then finer levels, a chain holding none whose copies ask for it first, then those whose seen copies
		// ask for them, then the most levels short of what is asked, then the largest on screen, each only where it fits the
		// budget with the drops before it done (a pinned one, and the coarsest level of a chain asked for, whatever); then the
		// coarsest levels of chains none asks for taken back. A change to `levels` lets go of all of a chain.
		std::vector<Change> changes;
	};

	// `last` the fit of the plan before (a Fit as made for the first), `now` the clock `wanted` and `asked` are on.
	//
	// A chain's coarsest level is the least it is drawn by, and what its copies stand on while its finer ones are on their
	// way: every chain keeps it while there is room. Past the budget the finer levels no longer asked for go first, then the
	// coarsest levels of the chains none asks for -- their copies drawn by far forms of their own, or none placed --, those
	// asked for longest ago first, as many as the levels asked for need room for. They are taken back, those asked for last
	// first, once all that is asked for is held and they fit well inside the budget (lowerAt), so they do not go back and
	// forth on its edge.
	Plan plan(const std::vector<Chain>& chains, const PlanSettings& settings, Fit last, double now);

	// How much more of its error the scene's far forms may show after a plan made by a measure taken with `pressure`
	// (MeshStreaming::pressure): a quarter more while even what is asked at the least is past the budget, up to `most`; a
	// tenth less once that fits within `settings.lowerAt` of it, down to 1 -- quickly past it, slowly back, so it settles
	// inside; as it was in between.
	float pressureAfter(float pressure, const Plan& made, const PlanSettings& settings, float most);
}
