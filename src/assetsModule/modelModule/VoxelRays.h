#pragma once

#include <cstdint>
#include <vector>

#include "assetsModule/modelModule/VoxelModel.h"

// Rays through a level's voxels as the GPU draws them (sfe_voxel.glsl): each voxel a ray crosses stops what the rule says
// -- a sheet's piece of plane where the ray meets it inside the box (grown by the plane's reach), else the box as seen
// along the ray --, one behind another, each stopping what the ones before let through; what stops it is of the voxel's
// colour. What a model's voxels are measured by against its triangles (VoxelModel's levels' error), and what the tests
// of the voxels and of the scene's aggregates draw them by.
namespace SFE::VoxelRays {
	// A level's voxels as the rays walk them: its bricks in a grid of their places (-1 where none is), each brick's voxels
	// found by its bits.
	struct Field {
		double origin[3]{};
		double edge = 1.0;
		int dims[3]{};       // voxels along each axis
		int bricks[3]{};     // bricks along each axis
		std::vector<int32_t> brickAt;
		std::vector<VoxelBrick> brickList;
		const std::vector<Voxel>* voxels = nullptr;

		// The voxel at (i, j, k), null where none is.
		const Voxel* at(int i, int j, int k) const;
	};

	// The voxels of `brickCount` bricks from `firstBrick`, of a level whose voxel (0, 0, 0) has its low corner at `origin`,
	// `edge` a side, `dims` along each axis; each brick's voxels from its firstVoxel in `voxels`, which outlives the field.
	Field fieldOf(const std::vector<VoxelBrick>& bricks, uint32_t firstBrick, uint32_t brickCount, const std::vector<Voxel>& voxels,
		const float origin[3], float edge, const uint32_t dims[3]);
	Field fieldOf(const VoxelModel& model, uint32_t level);

	// What a voxel lets through of a ray along the unit `d` that crosses its box, `o` the ray's start in the voxel's own
	// frame (its centre 0, its edge 1).
	double voxelThrough(const Voxel& voxel, const double o[3], const double d[3]);

	// What the field shows of a ray: how much of it gets through, and the colour (linear) of what stops it times how much
	// of the ray each stops.
	struct Seen {
		double through = 1.0;
		double albedo[3]{};
	};
	// The ray from `o` along the unit `d`: every voxel it crosses, in turn.
	Seen trace(const Field& field, const double o[3], const double d[3]);
	// The same, what gets through alone.
	double through(const Field& field, const double o[3], const double d[3]);
}
