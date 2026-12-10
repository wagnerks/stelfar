#version 450 core
#include "sfe.glsl"

// The counts of a dispatch written by the GPU, for cmdDispatchIndirect to read: (4, 1, 1) at word 4, and past what an
// offset of 0 would read, a decoy of 99 groups, so a dispatch that read from the buffer's start writes far too much.
layout(local_size_x = 1) in;

layout(SFE_SET(0, 0), std430) writeonly buffer Counts {
    uint counts[];
};

void main() {
    counts[0] = 99u;
    counts[1] = 1u;
    counts[2] = 1u;
    counts[3] = 0u;
    counts[4] = 4u;
    counts[5] = 1u;
    counts[6] = 1u;
    counts[7] = 0u;
}
