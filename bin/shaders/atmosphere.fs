#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
layout(SFE_SET(0, 21)) uniform sampler2D cloudLayer;
// The painted clouds' pictures (scripts/cloud_sprites.py).
layout(SFE_SET(0, 23)) uniform sampler2D cloudSprites;
// The ceiling a deck of cloud closes into (scripts/cloud_sprites.py deck).
layout(SFE_SET(0, 24)) uniform sampler2D cloudDeck;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
} sky;

void main() {
    vec4 far = sky.invViewProj * vec4(vNdc, 0.5, 1.0);
    vec3 dir = normalize(far.xyz / far.w - sky.cameraPos.xyz);
    vec3 color = sfeSky(skyLut, cloudLayer, cloudSprites, cloudDeck, dir, sky.toSun.xyz, sky.sunColor.rgb, sky.cameraPos.w, sky.toSun.w, sfeCloudDrift(sky.wind, sky.sunColor.w), sky.sunColor.w, true, sky.wind.w, sky.paint);
    FragColor = vec4(color, 1.0);
}
