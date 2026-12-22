#pragma once

#include <array>
#include <cstdint>
#include <span>

#include "assetsModule/modelModule/VoxelModel.h"
#include "renderModule/PictureMeasure.h"

// A model's far forms measured against its triangles on the CPU, by the engine's one measure (renderModule/
// PictureMeasure.h), each drawn by its own draw's code: the triangles sent rays at as the voxels are made from them
// (TriangleRays), a level of voxels as voxel.fs draws it (VoxelRays), an impostor as impostor.fs draws it
// (sfe_impostor_hit.glsl, the very text) from frames made as the bake makes them. The engine measures each impostor it
// makes on the GPU (SceneImpostors, impostor_measure.cs: the triangles rasterized, the same hit); this measures it apart
// from the GPU's raster, so the two can be held to each other (FarFormReport.Models against the command `impostors`),
// and holds the voxels' rule -- a level errs by its edge -- to the measure, which the engine does not run on them.
namespace SFE::FarFormMeasure {
	using Render::PictureMeasure::kScales;

	// What a level of `model` strays from the triangles of `parts` -- the parts it was made from, or others -- by, in the
	// model's units: both drawn from the 26 ways round the model -- its axes, its edges' and its corners' diagonals --, a
	// texel half a voxel's edge (coarser for a model so finely made that would be more than 256 texels across: the measure
	// tells nothing finer than its texel).
	struct Level {
		float strays = 0.f;
		float texel = 0.f;
	};
	Level voxelLevel(const VoxelModel& model, uint32_t level, std::span<const VoxelPart> parts, const VoxelTextures& textures);

	// What an impostor of `parts` strays from them by: its frames made over the sphere round the parts' box as the bake
	// makes them (impostor_bake.vs: kSfeImpostorFrames a side, twice kSfeImpostorTexels a side each, over the upper half
	// alone for `hemi`), and the two drawn from the ways it is measured from (sfeImpostorTestPlace: the furthest from the
	// frames), or from the frames' own ways for `atFrames`, as many texels across.
	struct Impostor {
		float radius = 0.f;                // of the sphere round the parts' box
		float strays = 0.f;                // straysBy over every way, in the parts' units
		std::array<float, kScales> most{}; // the most over every way
		float texel = 0.f;                 // a texel of the pictures, in the parts' units
	};
	Impostor impostor(std::span<const VoxelPart> parts, const VoxelTextures& textures, bool hemi, bool atFrames = false);
}
