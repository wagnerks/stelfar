#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
// The clouds alone, into their own target a few times smaller than the picture (SkyPass): rgb their colour as much as
// they hide the sky behind (premultiplied), a how much; atmosphere.fs lays them over the sky.
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
// What the clouds are carved from (sfe_clouds.glsl, scripts/cloud_noise.py).
layout(SFE_SET(0, 23)) uniform sampler3D cloudShape;
layout(SFE_SET(0, 24)) uniform sampler3D cloudDetail;
layout(SFE_SET(0, 25)) uniform sampler2D cloudWeather;
// The scene's depth, 1 where nothing was drawn (SceneDepthPass).
layout(SFE_SET(0, 27)) uniform sampler2D sceneDepth;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
} sky;

void main() {
    // Marched only where the sky shows in the picture's pixels this one is read for, its own and those round it a
    // smoothly read texel reaches: under the trees, the ground and the hills nothing is looked at.
    ivec2 full = textureSize(sceneDepth, 0);
    int scale = max(int(float(full.x) * abs(dFdx(vNdc.x)) * 0.5 + 0.5), 1);
    ivec2 from = ivec2(gl_FragCoord.xy) * scale - scale / 2;
    bool open = false;
    for (int y = 0; y < 2 * scale && !open; ++y) {
        for (int x = 0; x < 2 * scale; ++x) {
            if (texelFetch(sceneDepth, clamp(from + ivec2(x, y), ivec2(0), full - 1), 0).r >= 1.0) {
                open = true;
                break;
            }
        }
    }
    vec4 clouds = vec4(0.0);
    float coverage = sky.toSun.w;
    // Towards the pixel: the point the sky's inverse matrix gives is from the eye (Atmosphere::skyParams).
    vec4 far = sky.invViewProj * vec4(vNdc, 0.5, 1.0);
    vec3 dir = normalize(far.xyz / far.w);
    // How wide a texel of the clouds' target is seen, radians: what a read as far off as the ray meets the layer covers.
    float pixel = max(length(dFdx(dir)), length(dFdy(dir)));
    if (open && coverage > 0.001 && dir.y > -0.02) {
        SfeSkyColours colours = sfeSkyColours(skyLut, dir, sky.toSun.xyz, sky.cameraPos.w, coverage, sky.paint);
        SfeCloudTones tones = sfeCloudTones(colours, sky.toSun.xyz, sky.sunColor.rgb, sky.cameraPos.w, sky.paint);
        SfeCloudLayer layer = sfeCloudLayer(sky.cameraPos.xyz, coverage, sky.paint[12].w, colours.deck, sfeCloudDrift(sky.wind, sky.sunColor.w), sky.clouds);
        vec3 skyColour = mix(colours.horizon, colours.zenith, pow(smoothstep(-0.02, sky.paint[5].w, dir.y), 0.8));
        clouds = sfeCloudMarch(cloudShape, cloudDetail, cloudWeather, dir, int(sky.clouds[5].x + 0.5), sky.clouds[9].w, pixel, true, layer, tones, skyColour, sky.clouds);
    }
    FragColor = clouds;
}
