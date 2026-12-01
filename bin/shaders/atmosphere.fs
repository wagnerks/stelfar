#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
layout(SFE_SET(0, 21)) uniform sampler2D cloudLayer;
// The clouds, marched into a target of their own a few times smaller than the picture (sky_clouds.fs, SkyPass), read
// smoothly between its pixels: rgb as much as they hide the sky (premultiplied), a how much.
layout(SFE_SET(0, 26)) uniform sampler2D cloudsMarched;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
} sky;

void main() {
    // Towards the pixel: the point the sky's inverse matrix gives is from the eye (Atmosphere::skyParams).
    vec4 far = sky.invViewProj * vec4(vNdc, 0.5, 1.0);
    vec3 dir = normalize(far.xyz / far.w);
    // The clouds read on their layer's level sheets (sfeCloudMarch): fixed in the world, they stand still as the eye
    // moves. Along the ray, a step begun somewhere new each frame and mixed over frames, they were grainy, shook as one
    // walked and swam as the camera turned; carried over now (sky_clouds.fs), each texel is a whole march at most a
    // block's texels less one frames old ("Clouds" / "march block"). A texel the sky shows in none of the pixels round it
    // is marked (alpha -1) and weighs nothing here.
    vec4 clouds = sky.toSun.w > 0.001 ? max(texture(cloudsMarched, vNdc * 0.5 + 0.5), vec4(0.0)) : vec4(0.0);
    vec3 color = sfeSky(skyLut, cloudLayer, clouds, dir, sky.toSun.xyz, sky.sunColor.rgb, sky.cameraPos.w, sky.toSun.w, sfeCloudDrift(sky.wind, sky.sunColor.w), sky.sunColor.w, true, sky.wind.w, sky.paint);
    FragColor = vec4(color, 1.0);
}
