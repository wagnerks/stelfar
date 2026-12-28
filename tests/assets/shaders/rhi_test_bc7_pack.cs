#version 450 core
#include "sfe.glsl"
#include "sfe_bc7.glsl"

// Packs sixteen by sixteen texels into blocks (sfe_bc7.glsl), a texel of `blocks` a block, two pictures one under the
// other: the first of an amount in the alpha, the second of a mark in it. rhi_test's BC7 test says what each texel is.
layout(local_size_x = 4, local_size_y = 4) in;

layout(SFE_SET(0, 0), rgba32ui) uniform writeonly uimage2D blocks;

void main() {
    ivec2 block = ivec2(gl_GlobalInvocationID.xy);
    for (int t = 0; t < 16; ++t) {
        ivec2 at = block * 4 + ivec2(t & 3, t >> 2);
        sfeBc7Texels[t] = vec4(float(at.x * 16), float(at.y * 16), float((at.x + at.y) * 8), float(255 - at.x * 16));
    }
    sfeBc7Pack();
    imageStore(blocks, block, uvec4(sfeBc7Words[0], sfeBc7Words[1], sfeBc7Words[2], sfeBc7Words[3]));
    for (int t = 0; t < 16; ++t) {
        ivec2 at = block * 4 + ivec2(t & 3, t >> 2);
        float mark = float((at.x * 7 + at.y * 3) % 5 < 2 ? 3 + 40 * block.x : 200 + block.y);
        sfeBc7Texels[t] = vec4(float(at.x * 16), 128.0, 0.0, mark);
    }
    sfeBc7PackMarked();
    imageStore(blocks, block + ivec2(0, 4), uvec4(sfeBc7Words[0], sfeBc7Words[1], sfeBc7Words[2], sfeBc7Words[3]));
}
