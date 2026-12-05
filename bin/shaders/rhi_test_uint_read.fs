#version 450 core
#include "sfe.glsl"

// The RGBA32UI target rhi_test_uint_write.fs drew, each channel's byte brought down to the bottom and out as a colour.
layout(SFE_SET(0, 0)) uniform usampler2D values;

layout(location = 0) out vec4 fragColor;

void main() {
    uvec4 v = texelFetch(values, ivec2(gl_FragCoord.xy), 0);
    fragColor = vec4(float(v.x), float(v.y >> 8u), float(v.z >> 16u), float(v.w >> 24u)) / 255.0;
}
