#version 450 core
#include "sfe.glsl"

// rhi_test_sampler_array.fs with each element read by an index the shader works out: a loop's counter, run to a
// length taken from the first texture's size, which no compiler can know. The counter is the same for every pixel
// (dynamically uniform), as a material's slot read from a buffer is. Shader model 5.0 indexes an array of textures
// only by a number written in the code, so Direct3D 11's HLSL writes the read again for each element; every element
// must still land in its own channel.
layout(location = 0) in vec2 vUv;
layout(location = 0) out vec4 fragColor;

layout(SFE_SET(0, 0)) uniform sampler2D testTextures[3];

void main() {
    int count = textureSize(testTextures[0], 0).x > 0 ? 3 : 0;
    vec4 channels = vec4(0.0, 0.0, 0.0, 1.0);
    for (int i = 0; i < count; ++i) {
        // At level 0: a derivative in a loop of a length only known as it runs is refused by shader model 5.0, and
        // this is about the index.
        channels[i] = textureLod(testTextures[i], vUv, 0.0).r;
    }
    fragColor = channels;
}
