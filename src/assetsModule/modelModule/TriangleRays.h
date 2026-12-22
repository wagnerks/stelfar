#pragma once

#include <memory>
#include <span>

#include "assetsModule/modelModule/VoxelModel.h"

// Rays sent at a model's triangles as its voxels are made from them (VoxelModel): every triangle a ray meets, nearest
// first, stopping what its material does where the ray meets it -- its colour's picture read as wide as the ray is across
// it -- of what the ones before let through; a one-sided part's triangle not met from behind, as it is not drawn from
// there. Nothing the engine draws or decides by: what the tests measure a far form's picture against, a level of its
// voxels or its impostor, to hold the rules the engine draws them by (an impostor's parallax, a voxel's edge).
namespace SFE::TriangleRays {
	// The parts' triangles and how each looks, in a grid over their box: made once, read by any number of rays at once.
	struct Triangles;
	// Of the parts and the textures their materials name; empty (no triangles) when none of the parts has any.
	std::shared_ptr<const Triangles> trianglesOf(std::span<const VoxelPart> parts, const VoxelTextures& textures);
	// The box round them.
	void boxOf(const Triangles& triangles, float lo[3], float hi[3]);

	// What the triangles show of a ray: how much of it gets through, the colour (linear) of what stops it and how far along
	// the ray that lies, each times how much of the ray it stops.
	struct Seen {
		double through = 1.0;
		double albedo[3]{};
		double along = 0.0;
	};
	// The ray from `o` along the unit `d`, `width` across where it meets them.
	Seen trace(const Triangles& triangles, const double o[3], const double d[3], double width);
}
