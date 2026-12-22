#version 450 core
// g_buffer.fs writing the depth where the eye's ray met the relief (SFE::Relief::depthOffset): GpuScene picks it.
#define SFE_GBUFFER_CUTOUT
#define SFE_GBUFFER_RELIEF_DEPTH
#include "sfe_gbuffer_surface.glsl"
