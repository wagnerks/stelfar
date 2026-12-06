#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

// A G-buffer material drawn in rounds (GeometryPass): what its fragment shader says of it, the programs it is drawn with
// in order, and how each round tests and marks the depth and the stencil.
namespace SFE::Render::Rounds {
	// What a fragment shader says of how it is drawn, each a #define at a line's start: its rounds (SFE_ROUNDS n), and that
	// those of them that shade may shade a block of pixels at once (SFE_COARSE_SHADING: it writes no depth there).
	struct Declared {
		uint32_t rounds = 1;
		bool coarse = false;
	};
	Declared declaredIn(std::string_view code);
	// The file's, read once and again after the shaders are reloaded.
	Declared declaredBy(const std::string& fragmentShader);

	// The stencil's value of a pixel a material drawn in rounds laid its depth on, for its rounds to shade.
	constexpr uint8_t kToShade = 1;
	// The most rounds a material is drawn in: a shader that says more, this many.
	constexpr uint32_t kMostRounds = 4;
	// The binding of set 0 (the frame set) that holds which pixels each round leaves to the next (sfe_rounds.glsl).
	constexpr uint32_t kLeftBinding = 39;
	// The words what each round leaves takes for a picture of `width` by `height` and a material of `rounds`: a word a pixel
	// (sfe_rounds.glsl), a plane of them a round but the last, each plane its pixels row by row.
	uint32_t leftWords(uint32_t width, uint32_t height, uint32_t rounds);
	// The stencil a pixel holds while round `round` is to shade it: a bit a round up to it, the first the depth round's
	// (kToShade); the bit of each round after set where the one before left it the pixel (leftState).
	constexpr uint8_t stencilOf(const uint32_t round) { return static_cast<uint8_t>((2u << round) - 1u); }
	// What marks in the stencil the pixels round `round` - 1 left to `round` (sfe_rounds.glsl's bits), before `round` is
	// drawn: leftShader's program over the whole picture, no colour, no depth, the stencil's bit of `round` set where the
	// pixel holds round `round` - 1's and the program keeps it. So the round runs on those alone, the rest rejected before
	// they are shaded; asked of its own costly program, it was run on every pixel to find them (a valley's ground 0.22 ms).
	std::string leftShader(uint32_t round);
	void leftState(GraphicsPipelineDesc& desc, uint32_t round);

	// What a material drawn in `rounds` is drawn with, in order: one round, its shader as it is; more, a round that lays its
	// depth first (the variant SFE_DEPTH_ROUND), then each round (SFE_ROUND=n), after whatever variant the name has.
	std::vector<std::string> shaders(const std::string& fragmentShader, uint32_t rounds);

	// A pipeline of such a material, by the round its fragment shader's name says (shaders'). The depth round lays the
	// depth (the shader's own where it moves it) and nothing else, and marks each pixel it lays to be shaded (kToShade).
	// Each round after shades where that depth is and the stencil holds its own (stencilOf), and writes neither: a round
	// leaves a pixel to the next by a bit of its own (sfe_rounds.glsl, binding kLeftBinding, GeometryPass's) and discards
	// it, and those bits are put in the stencil before the next (leftState). So each tests before it shades
	// (layout(early_fragment_tests)), run on no pixel hidden by what was drawn over the depth, and may shade a block of
	// pixels at once where the shader says so. (A round that marked the stencil itself could not: the mark is made at the
	// test, before a discard could take it back, so it was tested after it shaded.) A shader of one round is drawn as it
	// is, and shades so too where it says
	// so: the depth it lays is the fixed function's, each pixel's still. A pipeline of no round of a shader of more is
	// left as it is.
	void state(GraphicsPipelineDesc& desc, const std::string& fragmentShader, const Declared& declared);
}
