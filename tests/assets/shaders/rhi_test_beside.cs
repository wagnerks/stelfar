#version 450 core
#include "sfe.glsl"

layout(local_size_x = 4) in;

layout(SFE_SET(0, 0), std430) readonly buffer From {
    uint from[];
};
layout(SFE_SET(0, 1), std430) writeonly buffer To {
    uint to[];
};
layout(SFE_SET(0, 2)) uniform sampler2D drawn;
layout(SFE_SET(0, 3), rgba8) uniform writeonly image2D made;

void main() {
    // What was there plus the red of what was drawn, a whole byte: a slot read before it was written, or a picture read
    // before it was drawn, gives another number.
    uint i = gl_GlobalInvocationID.x;
    uint red = uint(texelFetch(drawn, ivec2(0), 0).r * 255.0 + 0.5);
    to[i] = from[i] + red;
    imageStore(made, ivec2(int(i), 0), vec4(float(i + 1u), float(red), float((from[i] + red) & 0xFFu), 255.0) / 255.0);
}
