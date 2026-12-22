#version 450 core
#include "sfe.glsl"
#include "sfe_sky_cover_push.glsl"
// What the eye does not make up of the dark that what keeps the sky's light out of where it stands makes (SkyCoverPass):
// the share of the sky left at the eye -- by what stands over it and by the enclosures round it (RenderData::ambient) --
// to the power of the stops the eye does not make up (AmbientVolumes::eyeAdaptation). One texel; luminance_adapt.fs
// eases it, sfe_tonemap.glsl's exposure takes it.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2DShadow skyCoverMap;

SFE_PUSH_BLOCK PushConstants {
    SfeSkyCoverEye pc;
};

#define SFE_SKY_COVER_MATRIX pc.matrix
#include "sfe_sky_cover_map.glsl"

void main() {
    float open = sfeSkyCoverOpen(pc.eye.x, pc.eye.y, pc.eye.z, 0.0, 1.0, 0.0, pc.eye.w);
    FragColor = vec4(pow(max(mix(1.0, open, pc.cover.x) * pc.cover.z, 1e-3), pc.cover.y), 0.0, 0.0, 1.0);
}
