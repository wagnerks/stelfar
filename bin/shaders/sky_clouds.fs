#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
// The clouds alone, into their own target a few times smaller than the picture (SkyPass): rgb their colour as much as
// they hide the sky behind (premultiplied), a how much; atmosphere.fs lays them over the sky. Of each two by two of the
// target one texel is marched a frame, another each frame in turn (carry.zw), and the other three carried over from the
// target as it was a frame ago (cloudsBefore), as far as the camera's turn has moved them on the screen (the clouds being
// far, by the direction alone); a texel with nothing to carry over filled after (sky_clouds_fill.fs). The march fixed in
// the world (sfeCloudMarch), a texel at most three frames old is what the march would give now as near as the clouds
// drift in that time: under a texel.
//
// The texel's march is shared by the two by two's four pixels, each a run of its reads along the ray, the four laid over
// each other near to far (sfeCloudMarchRun, sfeQuadShare). What a frame of the clouds waits on is their longest marches,
// the rays low over the horizon, more than how many there are: a quarter of the texels marched a lane each cost two
// thirds of all of them. Shared, each lane a quarter of the way, at 1080p against every texel marched every frame: on a
// clear day the sky 1.2 -> 0.7 ms on a meadow, 0.89 -> 0.42 in the valley, 0.32 -> 0.18 in the forest; under clouds
// 2.17 -> 1.40, 2.36 -> 1.57, 0.62 -> 0.40.
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
// What the clouds are carved from (sfe_clouds.glsl, scripts/cloud_noise.py).
layout(SFE_SET(0, 23)) uniform sampler3D cloudShape;
layout(SFE_SET(0, 24)) uniform sampler3D cloudDetail;
layout(SFE_SET(0, 25)) uniform sampler2D cloudWeather;
// The scene's depth, 1 where nothing was drawn (SceneDepthPass).
layout(SFE_SET(0, 27)) uniform sampler2D sceneDepth;
// The clouds' target as it was a frame ago.
layout(SFE_SET(0, 28)) uniform sampler2D cloudsBefore;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
    // SkyPass::CloudBlock's own. The projection by the camera's turn alone a frame ago: where a direction was on the
    // screen then.
    mat4 turnBefore;
    // x 1 when cloudsBefore holds last frame's clouds; zw the texel of each two by two marched this frame.
    ivec4 carry;
    // xy the clouds' target's size in texels, even each way.
    ivec4 target;
} sky;

// Whether the sky shows in any of the picture's pixels a texel of the clouds' target is smoothly read for (atmosphere.fs):
// those whose middles are nearer its middle than a texel's width. Under the trees, the ground and the hills nothing is
// marched, and such a texel is marked (alpha -1): no clouds there to carry over. The pixels are read four at a time and
// the reads all sent at once (read one by one, each waiting on the one before to know whether to go on, the sky on a
// cloudy meadow 0.1 ms more). A window "scale down" 4 wide is eight pixels, four reads each way; an odd window's last
// read takes one pixel past it, and past the picture's edge the edge's own (the sampler clamps).
const int kSfeShowsReads = 4;

bool sfeSkyShows(ivec2 texel) {
    ivec2 full = textureSize(sceneDepth, 0);
    vec2 across = vec2(full) / vec2(sky.target.xy);
    vec2 middle = (vec2(texel) + 0.5) * across;
    ivec2 from = ivec2(floor(middle - across - 0.5)) + 1;
    ivec2 reads = (ivec2(ceil(middle + across - 0.5)) - from + 1) / 2;
    vec2 perPixel = 1.0 / vec2(full);
    float far = 0.0;
    for (int y = 0; y < kSfeShowsReads; ++y) {
        for (int x = 0; x < kSfeShowsReads; ++x) {
            if (x < reads.x && y < reads.y) {
                // The two by two from `from` + 2(x, y): a read between their middles.
                vec4 depth = textureGather(sceneDepth, vec2(from + 2 * ivec2(x, y) + 1) * perPixel, 0);
                far = max(far, max(max(depth.x, depth.y), max(depth.z, depth.w)));
            }
        }
    }
    return far >= 1.0;
}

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
void sfeQuadShare(vec4 v, ivec2 texel, out vec4 v0, out vec4 v1, out vec4 v2, out vec4 v3) {
    bool right = (texel.x & 1) != 0;
    bool upper = (texel.y & 1) != 0;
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
vec4 sfeQuadOver(vec4 v, ivec2 texel) {
    vec4 v0, v1, v2, v3;
    sfeQuadShare(v, texel, v0, v1, v2, v3);
    return sfeCloudOver(sfeCloudOver(v0, v1), sfeCloudOver(v2, v3));
}

void main() {
    ivec2 texel = ivec2(gl_FragCoord.xy);
    // Towards the pixel: the point the sky's inverse matrix gives is from the eye (Atmosphere::skyParams).
    vec4 far = sky.invViewProj * vec4(vNdc, 0.5, 1.0);
    vec3 dir = normalize(far.xyz / far.w);
    // How wide a texel of the clouds' target is seen, radians: what a read as far off as the ray meets the layer covers.
    // The same for the four lanes of a two by two (the coarse derivative), whose march they share.
    float pixel = max(length(dFdxCoarse(dir)), length(dFdyCoarse(dir)));
    // The texel of this two by two marched this frame, towards its middle.
    ivec2 marched = texel - (texel & 1) + sky.carry.zw;
    vec2 ndc = vNdc + vec2(marched - texel) * vec2(dFdxCoarse(vNdc.x), dFdyCoarse(vNdc.y));
    vec4 farMarched = sky.invViewProj * vec4(ndc, 0.5, 1.0);
    vec3 dirMarched = normalize(farMarched.xyz / farMarched.w);
    // Its march in four runs one after another along the ray, one a lane, near to far by the lane's place in the two by
    // two: each lane a quarter of the way to go, the march's length what a frame waits on.
    bool open = sfeSkyShows(marched);
    SfeCloudRun run = SfeCloudRun(vec4(0.0, 0.0, 0.0, 1.0), vec4(0.0, 0.0, 0.0, 1.0), 1.0);
    if (open) {
        run = sfeCloudsMarchedRun(dirMarched, pixel, (texel.x & 1) + 2 * (texel.y & 1), 4);
    }
    run.fine = sfeQuadOver(run.fine, texel);
    run.coarse = sfeQuadOver(run.coarse, texel);
    vec4 clouds = open ? sfeCloudRunSeen(run) : vec4(0.0, 0.0, 0.0, -1.0);
    if (all(equal(texel, marched))) {
        FragColor = clouds;
        return;
    }
    if (!sfeSkyShows(texel)) {
        FragColor = vec4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    if (sky.carry.x != 0) {
        // Carried over from where the direction was a frame ago, read smoothly but of the four texels mixed only those
        // with clouds (none marked: nothing marched there, no sky shown).
        vec4 then = sky.turnBefore * vec4(dir, 1.0);
        vec2 uv = then.xy / then.w * 0.5 + 0.5;
        if (then.w > 0.0 && all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
            vec2 at = uv * vec2(sky.target.xy) - 0.5;
            vec2 low = floor(at);
            vec2 f = at - low;
            // Read between the four's middles, so the four read are the ones the weights are for.
            vec2 between = (low + 1.0) / vec2(sky.target.xy);
            vec4 had = textureGather(cloudsBefore, between, 3);
            vec4 weight = vec4((1.0 - f.x) * f.y, f.x * f.y, f.x * (1.0 - f.y), (1.0 - f.x) * (1.0 - f.y)) * step(0.0, had);
            float sum = weight.x + weight.y + weight.z + weight.w;
            if (sum > 0.0) {
                FragColor = vec4(dot(weight, textureGather(cloudsBefore, between, 0)), dot(weight, textureGather(cloudsBefore, between, 1)),
                                 dot(weight, textureGather(cloudsBefore, between, 2)), dot(weight, had)) / sum;
                return;
            }
        }
    }
    // Nothing to carry over (come into the picture, into sight past what hid it, or no frame before): marked (alpha -2)
    // for sky_clouds_fill.fs to fill from this frame's marched texels round it, till this texel's own turn.
    FragColor = vec4(0.0, 0.0, 0.0, -2.0);
}
