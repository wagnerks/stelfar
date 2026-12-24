#pragma once

#include <cstdint>
#include <memory>
#include <vector>

#include "ecss/Types.h"

namespace SFE::ComponentsModule {
	// Cells of a heightfield whose ground is given finer than its samples, and drawn by a model of the application's: a bank
	// overhung by its turf, a kerb, a ditch, what two samples cannot say. The field's own mesh leaves them out
	// (heightfieldModel, and the ground drawn dense near the camera), so the model must cover each of them whole; what the
	// scatter lays there stands on these heights (sfe_scatter.glsl).
	struct HeightfieldFine {
		int per = 0;                // pieces a cell's side is cut into
		std::vector<int32_t> cells; // (samples - 1) squared, row by row: which of the squares in `heights` is the cell's, -1 none
		std::vector<float> heights; // a square of (per + 1) squared heights each, over the cell on the grid, row by row
	};

	// Ground of heights: `samples` x `samples` heights `size` metres across, centred on the entity's origin, row by
	// row along z from -size/2, each row along x from -size/2, size / (samples - 1) apart, in the entity's local space;
	// it stands unturned and unscaled. The physics collides with it (a TerrainCollider field, PhysicsSystem), with or
	// without a model; it is drawn only by a model made of it (AssetsModule::heightfieldModel); its height between
	// samples is the triangle drawn there (AssetsModule::heightfieldHeight). Not read from a scene: whatever makes the
	// heights attaches it.
	struct HeightfieldComponent {
		int samples = 0;
		float size = 0.f;
		std::shared_ptr<const std::vector<float>> heights;
		// What the heights are made from: the same key for the same heights (and shifts and finer cells). What is built of them goes by it
		// -- its mesh's levels of detail on disk (heightfieldModel).
		uint64_t key = 0;
		// How far each sample's vertex is moved off its place, metres along x, up and along z, sample by sample as the
		// heights (3 x samples squared of them); or none. A vertex put on a crease running slantwise over the grid
		// (heightfieldCreases: a bank's top, a road's edge, drawn along it, not in steps a cell long), its height the
		// ground's there; or ground that leans in under what is over it, which heights alone cannot make (a bank's face
		// the water washed back in). Its mesh is drawn moved (heightfieldModel, and the ground drawn dense near the camera,
		// TerrainPatch::shifts), each vertex's texCoords where it is drawn; its height (heightfieldHeight), what the
		// physics collides with and what stands on it go by the heights alone, on the grid.
		std::shared_ptr<const std::vector<float>> shifts;
		// How each cell is split, (samples - 1) squared, row by row: 1 along the diagonal from its first corner to the one
		// across (+x +z), 0 from its +x corner to its +z one, as heightfieldHeight goes by; or none, all 0.
		std::shared_ptr<const std::vector<uint8_t>> diagonals;
		// The cells given finer; or none. Its height (heightfieldHeight) and what the physics collides with stay the samples'.
		std::shared_ptr<const HeightfieldFine> fine;
	};
}

template<> struct ecss::AllowNonTrivial<SFE::ComponentsModule::HeightfieldComponent> : std::true_type {};
