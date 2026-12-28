#version 450 core
#include "sfe.glsl"
// The rate each block of the G-buffer is shaded at, a texel a block (GeometryPass::updateShadingRate), from the frame
// before as it was shown: where two pixels side by side differed by less than its limit over the block, one fragment
// shades both. The difference is the root of the mean square, not the mean: a plain block with a few strong strokes in
// it (print on a dial, a crack, a wire) loses them shaded coarsely, though on the mean it is plain. Each pixel's look
// is taken from where it was then (the G-buffer's velocity, the motion it moved by), so a block is judged by what it
// shows now. The value: (log2 width << 2) | log2 height, 0 a pixel a fragment.
// The limit for a way (across, down) is what hides the loss: the block's own grain the other way. Among grain as strong
// both ways a fragment of two pixels is one more grain; but lines (ripples in mud, planks, furrows) differ across
// themselves alone, and shaded two pixels across them, on a face plain along them, they ran together into a broad
// pattern of their own, a square of it beside the blocks shaded finely. Such a block still goes coarse along its lines.
// A work group a block: each invocation the 2 x 2 pixels it is given of it, then their sums added up.
layout(local_size_x = 8, local_size_y = 8) in;

// The frame before, as shown (FrameId::Final): tone mapped, of any size.
layout(SFE_SET(0, 0)) uniform sampler2D picture;
// That frame's G-buffer velocity: a pixel at uv was at uv - velocity the frame before it.
layout(SFE_SET(0, 1)) uniform sampler2D velocity;
// The rates, a texel a block.
layout(SFE_SET(0, 2), r8ui) uniform writeonly uimage2D rates;

layout(SFE_SET(0, 15), std140) uniform Params {
    vec4 render; // xy: the render's size in pixels; z: a block's pixels a side
    vec4 limits; // the root mean square difference two pixels may have: x at the most, y where the block is plain the other way, z of what it is the other way
} params;

// The pairs' differences, their sum and their squares' (xy of two pixels of one fragment, were the block shaded coarsely;
// zw of two fragments), across and down, and how many pairs they are of (across, then down).
shared vec4 across[64];
shared vec4 down[64];
shared vec4 pairs[64];
// The differences between two fragments again, across and down, summed with the sign turned from each to the next: how much
// they go up and down by turns, as the pixels go the fragments are shaded at (sfeShadedPixel).
shared vec2 turns[64];

// What a picture's texel shows as on screen, clamped to it: sfeLuma of the displayable part.
float luma(vec3 c) {
    return sfeLuma(clamp(c, 0.0, 1.0));
}

// How steadily two pixels side by side differ (a slope: light over a face), of the pairs `sums` of `n`: the same whether
// the block was shaded finely or coarsely, when those within a fragment are alike and those between two twice it.
float slopeOf(vec4 sums, vec2 n) {
    const vec2 mean = sums.xz / max(n, vec2(1.0));
    return 0.5 * (mean.x + mean.y);
}

// The mean square of what they differ by about that slope, the block's grain: by the kind of pairs that has more of it,
// as shaded coarsely only those between two fragments have any. (By all of them, ripples at the limit measured under half
// of it once shaded coarsely, and the block never came back.) `turned` of it goes up and down by turns, as much of that
// as the slope is no more than the slope, seen from the pixels the fragments are shaded at.
float grainOf(vec4 sums, vec2 n, float turned) {
    const vec2 mean = sums.xz / max(n, vec2(1.0));
    const vec2 grain = sums.yw / max(n, vec2(1.0)) - mean * mean;
    const float byTurns = abs(turned) / max(n.y, 1.0);
    const float own = max(byTurns - abs(slopeOf(sums, n)), 0.0);
    return max(max(grain.x, grain.y - byTurns * byTurns + own * own), 0.0);
}

void main() {
    const vec2 size = params.render.xy;
    const int n = int(params.render.z);
    const ivec2 first = ivec2(gl_WorkGroupID.xy) * n;
    const vec2 texel = 1.0 / size;
    vec4 mineAcross = vec4(0.0);
    vec4 mineDown = vec4(0.0);
    vec4 minePairs = vec4(0.0);
    vec2 mineTurns = vec2(0.0);
    // Each 2 x 2 of the block: its pixels' differences across and down, as a fragment two wide or two high would lose.
    // Every other one a pixel on, across and down: a block shaded coarsely shows nothing within a fragment, only between
    // two of them, and judged by the pixels of one fragment alone it would stay coarse whatever came to be drawn there.
    for (int y = int(gl_LocalInvocationID.y) * 2; y < n; y += 16) {
        for (int x = int(gl_LocalInvocationID.x) * 2; x < n; x += 16) {
            const ivec2 on = ivec2((y >> 1) & 1, (x >> 1) & 1);
            const ivec2 p = first + ivec2(x, y) + on;
            if (float(p.x + 1) >= size.x || float(p.y + 1) >= size.y) {
                continue;
            }
            const vec2 middle = vec2(p + 1) * texel;
            const vec2 was = middle - texture(velocity, middle).xy;
            const float a = luma(texture(picture, was + texel * vec2(-0.5, -0.5)).rgb);
            const float b = luma(texture(picture, was + texel * vec2(0.5, -0.5)).rgb);
            const float c = luma(texture(picture, was + texel * vec2(-0.5, 0.5)).rgb);
            const float d = luma(texture(picture, was + texel * vec2(0.5, 0.5)).rgb);
            const vec4 between = vec4(b - a, d - c, c - a, d - b);
            const vec2 sideways = vec2(between.x + between.y, dot(between.xy, between.xy));
            const vec2 downwards = vec2(between.z + between.w, dot(between.zw, between.zw));
            mineAcross += on.x == 0 ? vec4(sideways, 0.0, 0.0) : vec4(0.0, 0.0, sideways);
            mineDown += on.y == 0 ? vec4(downwards, 0.0, 0.0) : vec4(0.0, 0.0, downwards);
            minePairs += 2.0 * vec4(1 - on.x, on.x, 1 - on.y, on.y);
            mineTurns += vec2(on * (1 - 2 * ((p >> 1) & 1))) * vec2(sideways.x, downwards.x);
        }
    }
    const uint at = gl_LocalInvocationIndex;
    across[at] = mineAcross;
    down[at] = mineDown;
    pairs[at] = minePairs;
    turns[at] = mineTurns;
    memoryBarrierShared();
    barrier();
    for (uint span = 32u; span > 0u; span >>= 1u) {
        if (at < span) {
            across[at] += across[at + span];
            down[at] += down[at + span];
            pairs[at] += pairs[at + span];
            turns[at] += turns[at + span];
        }
        memoryBarrierShared();
        barrier();
    }
    if (at == 0u) {
        const vec2 slope = vec2(slopeOf(across[0], pairs[0].xy), slopeOf(down[0], pairs[0].zw));
        const vec2 grain = vec2(grainOf(across[0], pairs[0].xy, turns[0].x), grainOf(down[0], pairs[0].zw, turns[0].y));
        const vec3 limits = params.limits.xyz * params.limits.xyz;
        const vec2 most = clamp(grain.yx * limits.z, min(limits.y, limits.x), limits.x);
        const bvec2 coarse = bvec2(slope.x * slope.x + grain.x < limits.x && grain.x < most.x,
                                   slope.y * slope.y + grain.y < limits.x && grain.y < most.y);
        imageStore(rates, ivec2(gl_WorkGroupID.xy), uvec4((coarse.x ? 4u : 0u) | (coarse.y ? 1u : 0u)));
    }
}
