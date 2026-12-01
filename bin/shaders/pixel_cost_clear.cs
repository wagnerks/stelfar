#version 450 core
#include "sfe.glsl"
// The pixel cost view's buffer cleared for the next frame (PixelCostPass), a region at a time: its head, its width and
// its height, written again, its pixels nought.
layout(local_size_x = 256) in;

layout(SFE_SET(0, 0), std430) writeonly buffer SfePixelCost { uint words[]; };

// Mirrors PixelCostPass::Clear.
SFE_PUSH_BLOCK PixelCostClear {
    uint offset; // the region's first word
    uint width;
    uint height;
    uint count;  // its words, its head's four among them
} region;

// Each thread a word in 256 of sixteen in a row, side by side with the group's others.
const uint kWordsAThread = 16u;

void main() {
    const uint base = gl_WorkGroupID.x * 256u * kWordsAThread + gl_LocalInvocationID.x;
    for (uint i = 0u; i < kWordsAThread; ++i) {
        const uint j = base + i * 256u;
        if (j < region.count) {
            words[region.offset + j] = j == 0u ? region.width : (j == 1u ? region.height : 0u);
        }
    }
}
