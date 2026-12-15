#version 450 core
#include "sfe.glsl"

// rhi_test_sampler_uv.fs at a level the test picks: z of the block is the level of detail read.
layout(location = 0) out vec4 fragColor;

layout(SFE_SET(0, 0)) uniform sampler2D testTexture;

layout(SFE_SET(0, 1), std140) uniform TestSampleUvBlock {
    vec4 uv; // xy the UV, z the level
} block;

void main() {
    fragColor = textureLod(testTexture, block.uv.xy, block.uv.z);
}
