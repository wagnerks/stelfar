#version 450 core
#include "sfe.glsl"

// The same buffer bound at three bindings of one dispatch, two of them writable: the way a pass hands
// one small buffer to every input a view has no use for. The shader writes Result as rhi_test_compute.cs
// does, reads the shared buffer's first element through two bindings, and writes its second through the
// other writable one.
layout(local_size_x = 4) in;

layout(SFE_SET(0, 0), std430) writeonly buffer Result {
    uint values[];
};

layout(SFE_SET(0, 1), std430) buffer StandInA {
    uint standInA[];
};

layout(SFE_SET(0, 2), std430) buffer StandInB {
    uint standInB[];
};

layout(SFE_SET(0, 3), std430) readonly buffer StandInC {
    uint standInC[];
};

void main() {
    uint i = gl_GlobalInvocationID.x;
    // The shared buffer starts with zeros: the branch is never taken.
    if (standInA[0] == 0x5EEDu) {
        standInA[2] = i;
    }
    if (i == 0u) {
        standInB[1] = 0x5EED0001u;
    }
    uint marker = standInC[0] == 0x5EEDu ? 1u : 0u;
    values[i] = (0xA5A50000u | (1000u + i * 7u)) + marker;
}
