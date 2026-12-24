#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "mathModule/Smooth.h"

// The rules the scatter (Render::Scatter, ScatterPass) goes by, on their own to be tried (engine_tests ScatterRules*):
// how far a thing is drawn and how fewer of them stand for the rest further off, which of a chunk's things are worth
// placing at all as far as it is, where the far ones on the line of the ground against the sky stand, and a card
// model's coarser levels. The shaders (sfe_scatter.glsl) have the same of the ones they use, word for word.
namespace SFE::Render::ScatterRules {
	// A cell's random number by its indices and a salt: the scatter's for every cell it places.
	inline uint32_t cellHash(const int x, const int z, const uint32_t salt) {
		uint32_t h = static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(z) * 19349663u ^ salt * 83492791u;
		h ^= h >> 13;
		h *= 0x5bd1e995u;
		h ^= h >> 15;
		return h;
	}

	inline float cellRandom(const int x, const int z, const uint32_t salt) {
		return static_cast<float>(cellHash(x, z, salt) >> 8) / 16777216.f;
	}

	// Metres out to which a thing that stands `pixels` tall at the least on a screen 1080 lines high is drawn, `size`
	// metres as it is seen, on a screen whose metre a metre away is `pixelsPerMetre` such pixels
	// (LodRule::sfeLodPixelsPerUnit): its reach with `pixels` the reach's, where fewer start to stand for the rest with
	// the thinning's.
	inline float metresAt(const float size, const float pixelsPerMetre, const float pixels) {
		return size * pixelsPerMetre / (std::max)(pixels, 1e-3f);
	}

	// The thinning past `full` metres: kept by the share of the ground each stands for, (full / d)^2, by its own lot in
	// [0, 1), and grown to make up for the ones left out, at most `most` times. One about to be dropped shrinks away over
	// the last quarter of its lot first, kept a third further out for it so the share drawn whole is the same: it was
	// whole one step and gone the next. Its scale, 0 when it is not drawn.
	inline float thinned(const float lot, const float d2, const float full, const float most) {
		if (d2 <= full * full) {
			return 1.f;
		}
		const float keep = full * full / d2;
		const float kept = keep * 1.33f;
		if (lot > kept) {
			return 0.f;
		}
		return (std::min)(1.f / std::sqrt(keep), most) * (1.f - Math::smooth(0.75f * kept, kept, lot));
	}

	// Metres out to which a layer's things are drawn whole, before fewer of them stand for the rest: where the least size
	// its kinds are seen as, `leastSize`, falls under the thinning's pixels (metresAt); all of `reach`, the farthest its
	// kinds are drawn, where its things tile the ground (Scatter::Layer::tiles), none of which thin.
	inline float wholeTo(const float leastSize, const float reach, const bool tiles, const float pixelsPerMetre, const float fullPixels) {
		return tiles ? reach : metresAt(leastSize, pixelsPerMetre, fullPixels);
	}

	// The band of a chunk whose nearest point is `nearest` metres from the eye, its layer's things whole within `full`
	// metres (the nearest any of its kinds starts to thin): 0 out to twice it, one more for each doubling after.
	inline int band(const float nearest, const float full) {
		if (full <= 0.f) {
			return 0;
		}
		return static_cast<int>(std::floor(std::log2((std::max)(nearest, full) / full)));
	}

	// The nearest metres a chunk of band `b` is from the eye: 0 for the first, `full` times 2^b after.
	inline float bandFrom(const int b, const float full) {
		return b <= 0 ? 0.f : full * std::exp2(static_cast<float>(b));
	}

	// Whether a thing of lot `lot` whose kind thins past `full` metres is worth placing in a chunk of a band whose nearest
	// is `from` metres out: it may be kept somewhere in the chunk (thinned keeps no lot above 1.33 (full / d)^2, and the
	// chunk is no nearer than `from`). And a kind whose reach falls short of `from` has nothing there.
	inline bool worthPlacing(const float lot, const float full, const float reach, const float from) {
		if (from <= 0.f) {
			return true;
		}
		if (reach < from) {
			return false;
		}
		const float share = full / (std::max)(from, full);
		return lot <= 1.33f * share * share;
	}

	// The room a chunk's slot of band `b` has, of a whole chunk's: a fifth more than the share worthPlacing keeps at its
	// nearest, never more than all.
	inline float bandRoom(const int b) {
		return b <= 0 ? 1.f : (std::min)(1.f, 1.6f * std::exp2(-2.f * static_cast<float>(b)));
	}

	// The far things' lattices, on the line of the ground against the sky: the finest's cells `spacing` metres apart from
	// where the near ones shrink away, each further one's twice the one before's. Each coarser cell is one of the four
	// finer ones under it, picked at random, down to the finest: so a coarser lattice's cells are some of the finer one's,
	// standing where they stood, and as the eye goes back from them the cells of the finer one that are not in the
	// coarser shrink away and the rest stay.
	// The finest cell lattice `level`'s cell (cx, cz) is.
	inline std::array<int, 2> representative(const int level, int cx, int cz) {
		for (int l = level; l > 0; --l) {
			const uint32_t child = cellHash(cx, cz, 40u + static_cast<uint32_t>(l)) & 3u;
			cx = cx * 2 + static_cast<int>(child & 1u);
			cz = cz * 2 + static_cast<int>(child >> 1);
		}
		return { cx, cz };
	}

	// The coarsest of `lattices` lattices the finest cell (x, z) stands in: up while it is the cell its parent picked.
	inline int rank(int x, int z, const int lattices) {
		int r = 0;
		for (; r < lattices - 1; ++r) {
			const int upX = x >> 1;
			const int upZ = z >> 1;
			const uint32_t child = cellHash(upX, upZ, 40u + static_cast<uint32_t>(r + 1)) & 3u;
			if (x != upX * 2 + static_cast<int>(child & 1u) || z != upZ * 2 + static_cast<int>(child >> 1)) {
				break;
			}
			x = upX;
			z = upZ;
		}
		return r;
	}

	// Which lattice is drawn `d` metres out, from `from`: log2(d / from), as a number to blend by, in [0, lattices).
	inline float level(const float d, const float from, const int lattices) {
		return std::clamp(std::log2((std::max)(d, from) / from), 0.f, static_cast<float>(lattices) - 0.001f);
	}

	// How much of a cell of rank `rank` is left at `level`: whole until three quarters of the way to the next coarser
	// lattice, gone at it unless it stands in that one too; the coarsest's always whole.
	inline float lasts(const int rank, const float level, const int lattices) {
		if (rank >= lattices - 1) {
			return 1.f;
		}
		return 1.f - Math::smooth(static_cast<float>(rank) + 0.75f, static_cast<float>(rank) + 1.f, level);
	}

	// Whether a thing `tall` metres high on ground `ground`, `d` metres out from an eye `eyeY` high, comes up to a horizon
	// the tangent of whose angle is `highest`: to within `below` of its height and `spacing` metres under it.
	inline bool reachesHorizon(const float ground, const float tall, const float d, const float eyeY, const float highest, const float below,
		const float spacing) {
		return ground + tall - eyeY >= highest * d - tall * below - spacing;
	}

	// A card model's coarser level: its biggest cards alone, widened. The mesh split into the cards it is made of
	// (triangles joined by a shared vertex), the largest kept until they hold `share` of the whole area, in the mesh's own
	// order; each kept card widened about its own long axis (the line through its middle that its points spread along
	// most), so a blade keeps its root, its length and its lean, by `widen` of the area the ones left out held: 1 + widen
	// * (all / kept - 1) times as wide. Its vertices are its own, each `from` one of the mesh's and moved `at`; `indices`
	// number them from 0. A model of cards (blades, leaves) costs its vertices far off as near, a sliver thinner than a
	// pixel the alpha test mostly drops: the simplifier makes nothing of loose cards, no surface to collapse.
	struct CardLevel {
		std::vector<uint32_t> indices;
		std::vector<uint32_t> from;
		std::vector<std::array<float, 3>> at;
	};
	CardLevel cardLevel(const std::vector<uint32_t>& indices, const std::vector<std::array<float, 3>>& positions, float share, float widen);
	// Where each vertex's card (as cardLevel splits the mesh) is rooted, x and z: the middle of the lowest of it. All of a
	// blade's vertices so know the one place it stands at (scatter.vs hands it to the application's vertex hook).
	std::vector<std::array<float, 2>> cardFeet(const std::vector<uint32_t>& indices, const std::vector<std::array<float, 3>>& positions);
}
