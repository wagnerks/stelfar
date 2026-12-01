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

	// The stencil's value of a pixel a material drawn in rounds has still to shade; 0 once a round shaded it.
	constexpr uint8_t kToShade = 1;

	// What a material drawn in `rounds` is drawn with, in order: one round, its shader as it is; more, a round that lays its
	// depth first (the variant SFE_DEPTH_ROUND), then each round (SFE_ROUND=n), after whatever variant the name has.
	std::vector<std::string> shaders(const std::string& fragmentShader, uint32_t rounds);

	// A pipeline of such a material, by the round its fragment shader's name says (shaders'). The depth round lays the
	// depth (the shader's own where it moves it) and nothing else, and marks each pixel it lays to be shaded (kToShade).
	// Each round after shades where that depth is and the pixel is still to be shaded; a round before the last marks a
	// pixel shaded unless it leaves it to the next (discard). So no round writes depth, and each may shade a block of
	// pixels at once where the shader says so. A shader of one round is drawn as it is, and shades so too where it says
	// so: the depth it lays is the fixed function's, each pixel's still. A pipeline of no round of a shader of more is
	// left as it is.
	void state(GraphicsPipelineDesc& desc, const std::string& fragmentShader, const Declared& declared);
}
