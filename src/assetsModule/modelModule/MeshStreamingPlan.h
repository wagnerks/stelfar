#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

// What streaming a chain of levels of detail rests on, apart from the device, the files and the scene, so each is tried on
// its own (the engine's tests): the order its vertices are laid in, the ranges of the shared buffers given out and taken
// back, and the rule of which level each chain holds within a budget (MeshStreaming.h, MeshVaoRegistry).
namespace SFE::MeshStreaming {
	// The most levels a chain has: the full mesh and GpuMesh::kMaxLodErrors coarser ones.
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
		uint64_t free() const { return mFree; }
		uint64_t largest() const;
		// The length of the free range that ends at `end` (the buffer's end): 0 where none does.
		uint64_t endingAt(uint64_t end) const;
		// The free ranges, as many as there are pieces between the ranges given out.
		size_t pieces() const { return mByFirst.size(); }

	private:
		void insert(uint64_t first, uint64_t count);
		void erase(std::map<uint64_t, uint64_t>::iterator it);
		std::map<uint64_t, uint64_t> mByFirst;       // first -> count
		std::multimap<uint64_t, uint64_t> mByCount;  // count -> first
		uint64_t mFree = 0;
	};

	// Units of a buffer moved into another: `count` from `from` to `to`.
	struct Run {
		uint64_t from = 0;
		uint64_t to = 0;
		uint64_t count = 0;
	};
	// Ranges of a buffer, `at` their firsts and `counts` their lengths, none overlapping, laid one after another from
	// `start` in the order they lie: `at` made where each goes, and the runs that move them, neighbours that stay
	// neighbours one run.
	std::vector<Run> pack(std::vector<uint64_t>& at, const std::vector<uint64_t>& counts, uint64_t start);

	// The camera's pixels the scene's rule picks levels by (GraphicsSettings::lodPixels and lodLostPixels, sfe_lod.glsl):
	// what a coarser level may change, and the widest piece it may have lost, on a screen 1080 lines high.
	struct Screen {
		float lodPixels = 2.f;
		float lodLostPixels = 1.f;
	};

	// A chain as the plan sees it: its levels, what holding each takes, and what the screen asks of it.
	struct Chain {
		uint32_t levels = 1;
		// What holding it from each level on takes past its coarsest, which is always held (0 for that one).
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
		// The finest level held now.
		uint32_t held = 0;
		// The finest level something drawing it by itself holds it at whatever is asked (Held); kMostLevels for none.
		uint32_t pinned = kMostLevels;
		// When all the levels held were last asked for, on the caller's clock (seconds).
		double wanted = 0.0;
	};

	// The level the scene's culls draw a copy covering `pixels` across at (sfe_lod.glsl's sfeLodLevel, sfeLodAllowed of
	// the screen's pixels): the coarsest whose error and loss are within them. 0 pixels: the coarsest.
	uint32_t levelFor(const Chain& chain, float pixels, Screen screen);

	// The shares of the copies' pixels the levels are held for, so that what all ask for fits the budget: `unseen` of what
	// all copies ask for, `seen` of what those drawn on the last frame do. The unseen give way first, down to nothing (every
	// chain at what its seen copies ask, its coarsest where none is seen), and only then the seen: each chain a level
	// coarser as soon as its copies, scaled so, are small enough for it -- the same error on screen for all. Both 1: every
	// need whole.
	struct Fit {
		float seen = 1.f;
		float unseen = 1.f;
	};
	// The level to hold `chain` at: the finer of what its copies ask at `fit.unseen` of their pixels and its seen ones at
	// `fit.seen` of theirs, and its pinned level.
	uint32_t wantedLevel(const Chain& chain, Fit fit, Screen screen);

	struct PlanSettings {
		uint64_t budget = 0;       // what the chains' finer levels may hold together, past their coarsest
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
		// The bytes they hold now.
		uint64_t held = 0;
		// What the pinned ask for alone is past the budget: they are held all the same, and every other at its coarsest.
		bool over = false;
		// What to make: levels let go of first, which makes room, the longest unasked first; then finer levels, those
		// whose seen copies ask for them first, then the most levels short of what is asked, then the largest on screen.
		// A finer one only where it fits the budget with the drops before it done (a pinned one whatever).
		std::vector<Change> changes;
	};

	// `last` the fit of the plan before (a Fit as made for the first), `now` the clock `wanted` is on.
	Plan plan(const std::vector<Chain>& chains, const PlanSettings& settings, Fit last, double now);
}
