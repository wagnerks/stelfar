#pragma once

#include <algorithm>
#include <cstdint>

// The scene's rule of which level of a mesh's chain is drawn (gpu_cull.cs), for a pass that picks the levels of its own
// instances on the CPU: the very text of shaders/sfe_lod.glsl compiled as C++, so the two cannot part.
// sfeLodAllowed(lodPixels, bias, radius, pixelsPerUnit, distance, texelsPerMetre) is the share of a mesh's extent a
// level may stray by (or, of its own pixels, the widest piece it may lose), sfeLodLevel(errors and lost of levels 1 on,
// lodCount, allowed, allowedLost) the coarsest level within both;
// sfeLodPixelsPerUnit, sfeHalfSizePixels and sfeFullSizePixels count pixels on a screen 1080 lines high, whatever the
// frame's own.
namespace SFE::Render::LodRule {
#pragma push_macro("max")
#undef max
	using uint = std::uint32_t;
	using std::max;
#define SFE_LOD_FN inline
#include "../../bin/shaders/sfe_lod.glsl"
#undef SFE_LOD_FN
#pragma pop_macro("max")
}
