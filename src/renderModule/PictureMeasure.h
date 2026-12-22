#pragma once

#include <cstdint>
#include <span>

// How far a far form of a model -- its impostor, its voxels -- strays from its triangles, measured the one way for every
// form: the two drawn from the same way, each texel of a picture how much of it is covered and its linear colour times
// that, and the difference of the two looked at square by square at every scale, a texel, two, four... A square whose
// mean differs by no more than a share of a pixel (share(), Params Geometry/measureShare) shows as the same: so a scale
// at which every square does is one at which the far form cannot be told from the triangles, and what it strays by is that
// scale -- read off where its squares last differ by more, as what they differ by there over the share they may: an edge
// moved by d strays by d (by as little as half that where the squares' grid parts what moved, as it does few of a
// picture's edges), a stroke lost as wide as w by w, a speck or two of noise by a texel, a patch of the wrong colour by
// most of its size. What a view's threshold then judges is that, as it judges the triangles' own errors (a cluster's,
// a level's), in its pixels.
//
// The GPU measures each impostor as it is made (impostor_measure.cs, which gathers each scale's most as gather() does)
// and SceneImpostors reads what it strays by here. A model's voxels are not measured: a level errs by its edge, which the
// tests hold to this measure (tests/engine/FarFormMeasure, the impostor's measure there too, apart from the GPU's raster).
namespace SFE::Render::PictureMeasure {
	// The scales a picture's difference is looked at: a texel, then squares 2, 4, ... 128 texels a side.
	inline constexpr uint32_t kScales = 8;

	// The most a square's mean difference reaches at each scale (the largest of its four channels' sizes) of a picture
	// `side` texels a side, a power of two, whose difference is `difference` -- four floats a texel, rows one after another:
	// the cover's, then the colour's times it, each the far form's less the triangles' --, each into `most` where more
	// than it holds (so several pictures gather into one). Squares lie on their own scale's grid from the first texel.
	void gather(std::span<const float> difference, uint32_t side, std::span<float, kScales> most);

	// What a far form strays by, in the units of a texel of the pictures `most` was gathered from: where every square
	// differs by no more than `share` already at a texel, what the texels differ by, times a texel; else the coarsest scale
	// some square still differs by more at, times what it differs by there. 0 for pictures alike.
	float straysBy(std::span<const float, kScales> most, float texel, float share);

	// Params Geometry/measureShare: how much of a pixel's cover or colour two pictures may differ by and still show as the
	// same.
	float share();
}
