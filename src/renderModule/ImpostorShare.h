#pragma once

#include <array>
#include <cstdint>
#include <span>
#include <vector>

// How the impostors' atlas's cells are shared out among the shapes the views want impostors of (SceneImpostors::plan).
namespace SFE::Render::ImpostorShare {
	// The sizes of place: a whole layer of 4 x 4 cells, a quarter, a sixteenth (kSfeImpostorSizes); kSizes is none.
	constexpr uint32_t kSizes = 3;

	// A shape's want: how many copies the views wanted it for whose coarsest place that would do is each size, what one of
	// them costs to draw otherwise (the triangles of its coarsest level), the size of place it has made (kSizes: none), and
	// how many of the copies have each size the coarsest place whose texel shows no wider than a pixel of the picture.
	struct Demand {
		std::array<uint32_t, kSizes> copiesAt{};
		uint32_t weight = 1;
		uint32_t made = kSizes;
		std::array<uint32_t, kSizes> sharpAt{};
	};

	// The cells a place of `size` takes (none: 0).
	uint64_t cellsOf(uint32_t size);
	// The copies a place of `size` serves: those whose coarsest place that would do is it or coarser.
	uint64_t servedAt(const Demand& demand, uint32_t size);
	// The drawing a place of `size` saves: the copies it serves, each what it costs to draw otherwise.
	uint64_t savedAt(const Demand& demand, uint32_t size);
	// The pixels of the picture a place of `size` shows as sharp as it: the copies it is sharp enough for, each about as
	// many pixels across as the frames of the coarsest place sharp enough for it have texels.
	uint64_t sharpPixelsAt(const Demand& demand, uint32_t size);
	// Each shape's share, the size of place it is to have (kSizes: none), of `cells` cells in all: every shape starts with
	// none, and the step that makes some shape's place finer for the most drawing saved a cell is taken, then the next,
	// while cells are left. A step to the size a shape has made counts a quarter cheaper, so it is not made again for a few
	// copies come or gone. The cells left after make the places given finer the same way, by the pixels of the picture made
	// as sharp as it a cell, so what the atlas has room for shows as sharp as its triangles would.
	std::vector<uint32_t> share(std::span<const Demand> demands, uint64_t cells);
}
