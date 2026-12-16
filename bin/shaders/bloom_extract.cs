#version 450 core
#include "sfe.glsl"
#include "sfe_post.glsl"
// What glows, a quarter of the picture's size each way, for post.fs to lay over it (FinalPass): the picture after TAA
// (inputTexture) blurred over 5 x 5 taps two of its pixels apart, each the mean of a 2 x 2 of them, with the sun's rays
// and a glare's star added, through a soft knee. A work group a tile of 16 x 16 texels. The taps of neighbouring texels
// are each other's: the means a tile's taps read, (2 x 16 + 3) a side, read once into shared memory, blurred across and
// then down. A glare's star reads the picture at the middles of the 24 texels each way along its row and column (four
// of its pixels apart, the middle of a texel of this target): the middles along the tile's rows and columns read once
// too, and summed from there. As a fragment a texel read its 25 taps and the star's 96, nearly all of them its
// neighbours' as well, and the star cost most of the pass on any view with a glint in it.
layout(local_size_x = 16, local_size_y = 16) in;

layout(SFE_SET(0, 0)) uniform sampler2D inputTexture;
// SceneDepthPass's copy of the depth, the usual way round: 1 where nothing was drawn, the sky (white without one).
layout(SFE_SET(0, 1)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 4), rgba16f) uniform writeonly image2D bloom;

// The frames a glare source (kGlare) was last seen in, counted as params.extra.w counts this one's (modulo kGlareFrames):
// a frame's at its number's place modulo 3, so the two before it are read while it writes its own.
layout(SFE_SET(0, 16), std430) buffer GlareSeen {
    uint glareSeenAt[3];
};

// What is far brighter than anything lit: a glint mirroring the sun (kSfeShadeGlint).
const float kGlare = 60.0;
const uint kGlareFrames = 1u << 20;

const int kTile = 16;
// The means a tile's taps read each way: texel t's taps are the means 2t - 2 .. 2t + 2.
const int kSide = 2 * kTile + 3;
// The star's taps each way along a row and a column, a texel of this target apart.
const int kReach = 24;
const int kLine = kTile + 2 * kReach;
// The means and the blur across them, then, once the blur is done with them, the star's middles along the tile's rows and
// along its columns.
const int kAcross = kSide * kSide;
const int kColumns = kTile * kLine;
shared vec3 sTexels[kAcross + kSide * kTile > 2 * kColumns ? kAcross + kSide * kTile : 2 * kColumns];

// The blur's weights by how many taps off the middle.
const float kWeight[3] = float[](0.227027, 0.316216, 0.070270);

void main() {
    const ivec2 size = imageSize(bloom);
    const vec2 texel = 1.0 / vec2(textureSize(inputTexture, 0));
    const ivec2 tile = ivec2(gl_WorkGroupID.xy) * kTile;
    const ivec2 local = ivec2(gl_LocalInvocationID.xy);
    const int index = int(gl_LocalInvocationIndex);
    const int threads = kTile * kTile;

    // Mean m, each way: the 2 x 2 of the picture's pixels 2m + 1 and 2m + 2, read between them. A texel t's middle is mean
    // 2t (its pixels 4t + 1 and 4t + 2, as a fragment's TexCoords read them), its taps two pixels apart the means round it.
    const ivec2 first = 2 * tile - 2;
    for (int i = index; i < kSide * kSide; i += threads) {
        const ivec2 m = first + ivec2(i % kSide, i / kSide);
        sTexels[i] = max(textureLod(inputTexture, vec2(2 * m + 2) * texel, 0.0).rgb, vec3(0.0));
    }
    memoryBarrierShared();
    barrier();
    // Across: for each row of means, the taps of the tile's columns.
    for (int i = index; i < kSide * kTile; i += threads) {
        const int row = i / kTile;
        const int middle = row * kSide + 2 * (i % kTile) + 2;
        sTexels[kAcross + i] = kWeight[2] * (sTexels[middle - 2] + sTexels[middle + 2]) +
                               kWeight[1] * (sTexels[middle - 1] + sTexels[middle + 1]) + kWeight[0] * sTexels[middle];
    }
    memoryBarrierShared();
    barrier();
    // Down.
    const int down = kAcross + (2 * local.y + 2) * kTile + local.x;
    const float sum = kWeight[0] + 2.0 * (kWeight[1] + kWeight[2]);
    vec3 filtered = (kWeight[2] * (sTexels[down - 2 * kTile] + sTexels[down + 2 * kTile]) +
                     kWeight[1] * (sTexels[down - kTile] + sTexels[down + kTile]) + kWeight[0] * sTexels[down]) /
                    max(sum * sum, 1e-4);
    // This texel's middle, for the glare's source.
    const vec3 own = sTexels[(2 * local.y + 2) * kSide + 2 * local.x + 2];

    const ivec2 at = tile + local;
    const vec2 uv = (vec2(at) + 0.5) / vec2(size);
    // The sun's rays: the light between the camera and the sun, gathered along the line towards it, so every gap in
    // the clouds or the crowns that lets the bright sky through draws a shaft out of it. Bloom carries them, so they
    // are divided by its strength here and multiplied by it again with the rest of the glow.
    const vec2 sun = vec2(params.sunU, params.sunV);
    // Only near the sun: a shaft is gathered along the line to it, and far enough away that line holds nothing but
    // what the fade below throws away anyway.
    if (params.extra.x > 0.0 && params.sunInFront > 0.5 && params.bloomStrength > 0.0 && distance(uv, sun) < 0.8) {
        // Fading out towards the edges of the screen, and away altogether once the sun itself is off it: the line to
        // a sun beyond the edge ends there, and what it gathers piles up along that edge as a bright band. Nothing
        // gathered where it has faded out.
        const vec2 off = abs(uv - 0.5) * 2.0;
        const float beyond = max(max(-sun.x, sun.x - 1.0), max(-sun.y, sun.y - 1.0));
        const float onScreen = (1.0 - smoothstep(0.7, 1.0, max(off.x, off.y))) * (1.0 - smoothstep(0.0, 0.25, beyond));
        if (onScreen > 0.0) {
            const int kSteps = 16;
            const vec2 toSun = (sun - uv) / float(kSteps) * 0.9;
            vec2 p = uv;
            vec3 gathered = vec3(0.0);
            float weight = 1.0;
            float total = 0.0;
            for (int i = 0; i < kSteps; ++i) {
                p += toSun;
                // Only the sky, and only what is brighter than the scene around it: the sky in a gap, not the lit
                // ground. A surface, however bright, throws no shaft: gathered from too, a glint mirroring the sun (a
                // bald crown's), a pixel or two far brighter than the sky, drew a row of dashes down the screen away
                // from the sun, each pixel whose few steps happened to fall on it lit and those between not.
                const float sky = textureLod(sceneDepth, p, 0.0).r >= 1.0 ? 1.0 : 0.0;
                gathered += max(textureLod(inputTexture, p, 0.0).rgb - 1.6, vec3(0.0)) * sky * weight;
                total += weight;
                weight *= 0.94;
            }
            filtered += gathered / max(total, 1e-4) * params.extra.x * onScreen / params.bloomStrength;
        }
    }
    // A glare: what is far brighter than anything lit (kGlare) throws a star of rays well past the glow, a flash that
    // blinds. Nothing else in a frame comes near that bright, so elsewhere it is nothing -- and most frames have no
    // source at all. So a source tells the frames after it, and the rays are gathered only in the two after one was
    // seen: from the middles of the texels along this one's row and column, where no texel's own middle was that bright
    // nothing. By the two frames before this one alone, never by what this one writes, so every work group of a frame
    // gathers them or none: read as a source was written, the first frame of a glare drew its star in only the texels
    // that came after the source's.
    const uint frame = uint(params.extra.w);
    if (any(greaterThan(own, vec3(kGlare))) && all(lessThan(at, size))) {
        glareSeenAt[frame % 3u] = frame;
    }
    bool glared = false;
    for (int i = 0; i < 3; ++i) {
        const uint ago = (frame - glareSeenAt[i]) & (kGlareFrames - 1u);
        glared = glared || (ago >= 1u && ago <= 2u);
    }
    // The barriers in every frame's flow: `glared` is the same for the whole group (read from what frames before wrote),
    // but no compiler can tell, and Direct3D 11's takes no barrier where the invocations might part.
    const bool gather = params.bloomStrength > 0.0 && glared;
    barrier(); // the blur is done with the means
    if (gather) {
        // Row r's middles from the texel kReach before the tile's first to kReach past its last, then column c's.
        for (int i = index; i < 2 * kTile * kLine; i += threads) {
            const bool column = i >= kColumns;
            const int along = (column ? i - kColumns : i) % kLine - kReach;
            const int line = (column ? i - kColumns : i) / kLine;
            const ivec2 t = tile + (column ? ivec2(line, along) : ivec2(along, line));
            sTexels[i] = max(textureLod(inputTexture, vec2(4 * t + 2) * texel, 0.0).rgb - kGlare, vec3(0.0));
        }
    }
    memoryBarrierShared();
    barrier();
    if (gather) {
        vec3 star = vec3(0.0);
        const int row = local.y * kLine + local.x + kReach;
        const int column = kColumns + local.x * kLine + local.y + kReach;
        for (int i = 1; i <= kReach; ++i) {
            star += (sTexels[row - i] + sTexels[row + i] + sTexels[column - i] + sTexels[column + i]) * (1.0 - float(i) / 25.0);
        }
        filtered += star * 0.01 / params.bloomStrength;
    }
    if (any(greaterThanEqual(at, size))) {
        return;
    }
    const float lum = dot(filtered, vec3(0.2126, 0.7152, 0.0722));
    const float knee = 0.6;
    const float t = max(lum - 1.15, 0.0);
    const float w = t * t / (t + knee);
    imageStore(bloom, at, vec4(filtered * (w / max(lum, 1e-4)), 1.0));
}
