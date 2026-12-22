#version 450 core
// A furred surface's shell into the G-buffer (SFE::Fur, after g_buffer_fur.vs): the default surface, its strands cut
// out of it at its height in the fur (sfe_gbuffer_surface.glsl, SFE_GBUFFER_FUR).
#define SFE_GBUFFER_FUR
#include "sfe_gbuffer_surface.glsl"
