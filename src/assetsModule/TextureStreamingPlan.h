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
	// across. gpu_texture_need.cs works it out the same way.
	float pixelsPerUv(float distance, float nearest, float pixelsPerMetre, float metresPerUv, float scale);

	// The first level of `texture` to hold: the coarsest whose larger side still has `need` texels, 0 when only the whole
	// has, the tail when even that has more than is asked; then `bias` levels coarser, never past the tail. Pinned: 0.
	uint32_t wantedLevel(const Streamed& texture, uint32_t bias);
	// The device's bytes of its levels from `first` down.
	uint64_t heldBytes(const Streamed& texture, uint32_t first);

	struct PlanSettings {
		uint64_t budget = 0;       // the bytes all the streamed textures may hold
		uint32_t maxChanges = 4;   // changes under way at once, the busy ones among them
		double keepSeconds = 60.0; // levels no longer asked for kept this long while there is room for them
		// The bias made finer only where what that asks for fits in this share of the budget, so it does not go back and
		// forth by a level on the budget's edge.
		float lowerAt = 0.9f;
	};

	struct Change {
		size_t texture = 0; // its index among those planned
		uint32_t first = 0; // the first level it is to hold
	};

	struct Plan {
		// Levels every texture's need is made coarser by so that what they all ask for fits the budget.
		uint32_t bias = 0;
		// The bytes all of them ask for at that bias, the pinned whole.
		uint64_t asked = 0;
		// The bytes they hold now.
		uint64_t held = 0;
		// What to start: levels let go of first, which makes room, the longest unasked first; then finer levels read, those
		// furthest from what is asked first. Never more than the changes left of maxChanges; a finer one only where it fits
		// the budget with the drops before it done (a pinned one whatever).
		std::vector<Change> changes;
	};

	// `lastBias` the bias of the plan before, `now` the clock `wanted` is on.
	Plan plan(const std::vector<Streamed>& textures, const PlanSettings& settings, uint32_t lastBias, double now);
}
