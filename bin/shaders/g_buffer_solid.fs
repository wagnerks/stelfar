#version 450 core
// Shaded a block of pixels at once where the frame before was plain there (Render::Rounds, GeometryPass): nothing of it
// is cut out, and its depth is each pixel's still.
#define SFE_COARSE_SHADING
#include "sfe_gbuffer_surface.glsl"
