#version 450 core
#include "sfe.glsl"
// The rate each block of the G-buffer is shaded at, a texel a block (GeometryPass::updateShadingRate), from the frame
// before as it was shown: where two pixels side by side differed by less than `error` over the block, one fragment
// shades both. The difference is the root of the mean square, not the mean: a plain block with a few strong strokes in
// it (print on a dial, a crack, a wire) loses them shaded coarsely, though on the mean it is plain. Each pixel's look
// is taken from where it was then (the G-buffer's velocity, the motion it moved by), so a block is judged by what it
// shows now. The value: (log2 width << 2) | log2 height, 0 a pixel a fragment.
// A work group a block: each invocation the 2 x 2 pixels it is given of it, then their sums added up.
layout(local_size_x = 8, local_size_y = 8) in;

// The frame before, as shown (FrameId::Final): tone mapped, of any size.
layout(SFE_SET(0, 0)) uniform sampler2D picture;
// That frame's G-buffer velocity: a pixel at uv was at uv - velocity the frame before it.
layout(SFE_SET(0, 1)) uniform sampler2D velocity;
// The rates, a texel a block.
layout(SFE_SET(0, 2), r8ui) uniform writeonly uimage2D rates;

layout(SFE_SET(0, 15), std140) uniform Params {
    vec4 render; // xy: the render's size in pixels; z: a block's pixels a side; w: the root mean square difference two may have
} params;

shared vec3 sums[64]; // the squares' sums across and down, the pairs

// What a picture's texel shows as on screen, clamped to it: sfeLuma of the displayable part.
float luma(vec3 c) {
    return sfeLuma(clamp(c, 0.0, 1.0));
}

void main() {
    const vec2 size = params.render.xy;
    const int n = int(params.render.z);
    const ivec2 first = ivec2(gl_WorkGroupID.xy) * n;
    const vec2 texel = 1.0 / size;
    vec3 mine = vec3(0.0);
    // Each 2 x 2 of the block: its pixels' differences across and down, as a fragment two wide or two high would lose.
    // Every other one a pixel on, across and down: a block shaded coarsely shows nothing within a fragment, only between
    // two of them, and judged by the pixels of one fragment alone it would stay coarse whatever came to be drawn there.
    for (int y = int(gl_LocalInvocationID.y) * 2; y < n; y += 16) {
        for (int x = int(gl_LocalInvocationID.x) * 2; x < n; x += 16) {
            const ivec2 p = first + ivec2(x + ((y >> 1) & 1), y + ((x >> 1) & 1));
            if (float(p.x + 1) >= size.x || float(p.y + 1) >= size.y) {
                continue;
            }
            const vec2 middle = vec2(p + 1) * texel;
            const vec2 was = middle - texture(velocity, middle).xy;
            const float a = luma(texture(picture, was + texel * vec2(-0.5, -0.5)).rgb);
            const float b = luma(texture(picture, was + texel * vec2(0.5, -0.5)).rgb);
            const float c = luma(texture(picture, was + texel * vec2(-0.5, 0.5)).rgb);
            const float d = luma(texture(picture, was + texel * vec2(0.5, 0.5)).rgb);
            mine += vec3((a - b) * (a - b) + (c - d) * (c - d), (a - c) * (a - c) + (b - d) * (b - d), 2.0);
        }
    }
    const uint at = gl_LocalInvocationIndex;
    sums[at] = mine;
    memoryBarrierShared();
    barrier();
    for (uint span = 32u; span > 0u; span >>= 1u) {
        if (at < span) {
            sums[at] += sums[at + span];
        }
        memoryBarrierShared();
        barrier();
    }
    if (at == 0u) {
        const vec3 block = sums[0];
        const float most = params.render.w * params.render.w * max(block.z, 1.0);
        imageStore(rates, ivec2(gl_WorkGroupID.xy), uvec4((block.x < most ? 4u : 0u) | (block.y < most ? 1u : 0u)));
    }
}
