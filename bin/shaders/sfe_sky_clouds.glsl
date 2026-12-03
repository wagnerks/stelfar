#ifndef SFE_SKY_CLOUDS_GLSL
#define SFE_SKY_CLOUDS_GLSL
// The clouds' target's own, for the march and for what lays it out (sky_clouds_march.fs, sky_clouds.fs; SkyPass): its
// block, which of its texels shows the sky and towards where each looks. Needs sfe_sky.glsl first.

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
    // SkyPass::CloudBlock's own. The projection by the camera's turn alone a frame ago: where a direction was on the
    // screen then.
    mat4 turnBefore;
    // x 1 when cloudsBefore holds last frame's clouds; zw the texel of each block marched this frame.
    ivec4 carry;
    // xy the clouds' target's size in texels; z how many texels a block of it is each way, one of them marched a frame.
    ivec4 target;
    // xyz metres the eye has moved since the frame before.
    vec4 moved;
} sky;

// The scene's depth, 1 where nothing was drawn (SceneDepthPass).
layout(SFE_SET(0, 27)) uniform sampler2D sceneDepth;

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

// Towards `at` on the clouds' target (texels, a texel's middle at +0.5), from the eye: the point the sky's inverse matrix
// gives is from the eye (Atmosphere::skyParams), and the target is read where the picture's own coordinates put it
// (atmosphere.fs).
vec3 sfeCloudsToward(vec2 at) {
    vec2 ndc = at / vec2(sky.target.xy) * 2.0 - 1.0;
    vec4 far = sky.invViewProj * vec4(ndc, 0.5, 1.0);
    return normalize(far.xyz / far.w);
}

#endif
