#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace AssetsModule::TextureStreaming {
	// A streamed texture as the plan sees it: its whole chain, the levels the device holds of it and what the screen asks
	// of it. Apart from the device, the files and the scene, so the rule is tried on its own (the engine's tests).
	struct Streamed {
		uint32_t width = 0; // level 0's
		uint32_t height = 0;
		SFE::Render::TextureFormat format = SFE::Render::TextureFormat::BC7_UNORM;
		uint32_t levels = 1; // the whole chain's
		// The first level held whatever is asked: the levels from it down are always on the device.
		uint32_t tail = 0;
		// The first level held now. While its levels are being changed (busy), the finer of what it holds and what it gets.
		uint32_t first = 0;
		// The texels across its larger side the nearest of its users drawn asks for: 0 when none asks for more than the tail.
		float need = 0.f;
		// Of that, what the nearest of the users seen on the last frame asks for (no more than `need`).
		float seen = 0.f;
		// The texels across held whatever the budget, for what reads it now by itself and knows how finely (an impostor's
		// bake): 0 when none does.
		float held = 0.f;
		// Held whole whatever is asked: a user draws it that tells no need (a pass drawing it by itself).
		bool pinned = false;
		// Its levels being changed: left as they are until that is done.
		bool busy = false;
		// When all the levels held were last asked for, on the caller's clock (seconds).
		double wanted = 0.0;
	};

	// The pixels one unit of a mesh's UV covers on screen, seen from `distance` metres (its nearest point, held to at least
	// `nearest`): `pixelsPerMetre` those a metre covers a metre away, `metresPerUv` the metres a UV unit spans on the mesh
	// (GpuMesh::uvMetres), `scale` the copy's. A texture repeated `uvScale` times a unit asks for that over uvScale texels
	// across. gpu_need.cs works it out the same way.
	float pixelsPerUv(float distance, float nearest, float pixelsPerMetre, float metresPerUv, float scale);

	// The shares of the textures' needs held so that what all ask for fits the budget: `unseen` of what all their users ask
	// for, `seen` of what those seen on the last frame do. The unseen give way first, down to nothing (every texture at what
	// its seen users ask, its tail where none is seen), and only then the seen; within each, a texture whose need is least
	// over a level's texels gives that level up first, the nearest keeping theirs longest. Both 1: every need whole.
	struct Fit {
		float seen = 1.f;
		float unseen = 1.f;
	};

	// The coarsest level of `texture` whose larger side still has `texels`: 0 when only the whole has, the tail when even
	// that has more.
	uint32_t levelFor(const Streamed& texture, float texels);
	// The first level of `texture` to hold: the finest of those its `held`, `fit.unseen` of its `need` and `fit.seen` of its
	// `seen` take (levelFor). Pinned: 0.
	uint32_t wantedLevel(const Streamed& texture, Fit fit);
	// The device's bytes of its levels from `first` down.
	uint64_t heldBytes(const Streamed& texture, uint32_t first);

	struct PlanSettings {
		uint64_t budget = 0;       // the bytes all the streamed textures may hold
		uint32_t maxChanges = 4;   // changes under way at once, the busy ones among them
		double keepSeconds = 60.0; // levels no longer asked for kept this long while there is room for them
		// The shares raised only as far as what that asks for fits in this share of the budget, so the levels do not go back
		// and forth on the budget's edge.
		float lowerAt = 0.9f;
	};

	struct Change {
		size_t texture = 0; // its index among those planned
		uint32_t first = 0; // the first level it is to hold
	};

	struct Plan {
		// The shares of the needs held so that what they all ask for fits the budget.
		Fit fit;
		// The bytes all of them ask for at those, the pinned whole.
		uint64_t asked = 0;
		// The bytes they hold now.
		uint64_t held = 0;
		// What to start: levels let go of first, which makes room, the longest unasked first; then finer levels read, those
		// furthest from what is asked first. Never more than the changes left of maxChanges; a finer one only where it fits
		// the budget with the drops before it done (a pinned one whatever, and one short of its `held` as far as that).
		std::vector<Change> changes;
	};

	// `last` the fit of the plan before (a Fit as made for the first), `now` the clock `wanted` is on.
	Plan plan(const std::vector<Streamed>& textures, const PlanSettings& settings, Fit last, double now);
}
