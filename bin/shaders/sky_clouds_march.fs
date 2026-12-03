#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
#include "sfe_sky_clouds.glsl"
// This frame's march of the clouds (SkyPass): of each block of the clouds' target (sky.target.z texels each way) the one
// texel marched this frame (carry.zw), a two by two of this target a block, its four lanes sharing the march, each a run
// of its reads along the ray, the four laid over each other near to far (sfeCloudMarchRun, sfeQuadShare): rgb the clouds'
// colour as much as they hide the sky behind (premultiplied), a how much, all four the same; alpha -1 where the sky shows
// in none of the texel's pixels (nothing marched). sky_clouds.fs lays it out on the clouds' target, the other texels
// carried over from the frame before.
//
// What a frame of the clouds waits on is their longest marches, the rays low over the horizon, more than how many there
// are: a quarter of the texels marched a lane each cost two thirds of all of them. Shared, each lane a quarter of the
// way, at 1080p against every texel marched every frame: on a clear day the sky 1.2 -> 0.7 ms on a meadow, 0.89 -> 0.42
// in the valley, 0.32 -> 0.18 in the forest; under clouds 2.17 -> 1.40, 2.36 -> 1.57, 0.62 -> 0.40. And the marches of a
// frame side by side here, not where their texels lie: marched where they lay, a block of four each way with its one
// march cost three quarters of what one of two each way did, the waves as long as their longest march, only fewer of
// them busy.
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
// What the clouds are carved from (sfe_clouds.glsl, scripts/cloud_noise.py).
layout(SFE_SET(0, 23)) uniform sampler3D cloudShape;
layout(SFE_SET(0, 24)) uniform sampler3D cloudDetail;
layout(SFE_SET(0, 25)) uniform sampler2D cloudWeather;

// The `part`-th of `parts` runs of the clouds' march towards `dir` (sfeCloudMarchRun); `pixel` how wide a texel of the
// clouds' target is seen there, radians.
SfeCloudRun sfeCloudsMarchedRun(vec3 dir, float pixel, int part, int parts) {
    float coverage = sky.toSun.w;
    if (coverage <= 0.001 || dir.y <= -0.02) {
        return SfeCloudRun(vec4(0.0, 0.0, 0.0, 1.0), vec4(0.0, 0.0, 0.0, 1.0), 1.0);
    }
    SfeSkyColours colours = sfeSkyColours(skyLut, dir, sky.toSun.xyz, sky.cameraPos.w, coverage, sky.paint);
    SfeCloudTones tones = sfeCloudTones(colours, sky.toSun.xyz, sky.sunColor.rgb, sky.cameraPos.w, sky.paint);
    SfeCloudLayer layer = sfeCloudLayer(sky.cameraPos.xyz, coverage, sky.paint[12].w, colours.deck, sfeCloudDrift(sky.wind, sky.sunColor.w), sky.clouds);
    vec3 skyColour = mix(colours.horizon, colours.zenith, pow(smoothstep(-0.02, sky.paint[5].w, dir.y), 0.8));
    return sfeCloudMarchRun(cloudShape, cloudDetail, cloudWeather, dir, int(sky.clouds[5].x + 0.5), sky.clouds[9].w, pixel, true,
                            layer, tones, skyColour, sky.clouds, part, parts);
}

// The four lanes' `v`s of this pixel's two by two, by where each stands in it (x + 2y): a neighbour's is this lane's and
// the difference the fine derivative takes between the two. All four lanes call it alike, none of them left out.
void sfeQuadShare(vec4 v, ivec2 lane, out vec4 v0, out vec4 v1, out vec4 v2, out vec4 v3) {
    bool right = (lane.x & 1) != 0;
    bool upper = (lane.y & 1) != 0;
    vec4 dx = dFdxFine(v);
    vec4 beside = right ? v - dx : v + dx;
    vec4 dy = dFdyFine(v);
    vec4 over = upper ? v - dy : v + dy;
    vec4 dyBeside = dFdyFine(beside);
    vec4 across = upper ? beside - dyBeside : beside + dyBeside;
    vec4 ownLeft = right ? beside : v;
    vec4 ownRight = right ? v : beside;
    vec4 otherLeft = right ? across : over;
    vec4 otherRight = right ? over : across;
    v0 = upper ? otherLeft : ownLeft;
    v1 = upper ? otherRight : ownRight;
    v2 = upper ? ownLeft : otherLeft;
    v3 = upper ? ownRight : otherRight;
}

// What the four lanes' runs saw, laid over each other near to far: the 0th run nearest.
vec4 sfeQuadOver(vec4 v, ivec2 lane) {
    vec4 v0, v1, v2, v3;
    sfeQuadShare(v, lane, v0, v1, v2, v3);
    return sfeCloudOver(sfeCloudOver(v0, v1), sfeCloudOver(v2, v3));
}

void main() {
    ivec2 lane = ivec2(gl_FragCoord.xy);
    // The block this two by two marches for, and its texel marched this frame, towards its middle.
    ivec2 texel = (lane >> 1) * sky.target.z + sky.carry.zw;
    vec3 dir = sfeCloudsToward(vec2(texel) + 0.5);
    // How wide a texel of the clouds' target is seen, radians: what a read as far off as the ray meets the layer covers.
    float pixel = max(length(sfeCloudsToward(vec2(texel) + vec2(1.5, 0.5)) - dir), length(sfeCloudsToward(vec2(texel) + vec2(0.5, 1.5)) - dir));
    // Its march in four runs one after another along the ray, one a lane, near to far by the lane's place in the two by
    // two: each lane a quarter of the way to go, the march's length what a frame waits on. The same for the four lanes.
    bool open = all(lessThan(texel, sky.target.xy)) && sfeSkyShows(texel);
    SfeCloudRun run = SfeCloudRun(vec4(0.0, 0.0, 0.0, 1.0), vec4(0.0, 0.0, 0.0, 1.0), 1.0);
    if (open) {
        run = sfeCloudsMarchedRun(dir, pixel, (lane.x & 1) + 2 * (lane.y & 1), 4);
    }
    run.fine = sfeQuadOver(run.fine, lane);
    run.coarse = sfeQuadOver(run.coarse, lane);
    FragColor = open ? sfeCloudRunSeen(run) : vec4(0.0, 0.0, 0.0, -1.0);
}
