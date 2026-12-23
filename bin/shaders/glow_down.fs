#version 450 core
#include "sfe.glsl"
// A picture's next coarser level, half or a quarter of the one before each way (the wide glow's, FinalPass; the reflections',
// SSRPass): its middle and the four corners round it.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D finer;

void main() {
    const vec2 texel = 1.0 / vec2(textureSize(finer, 0));
    vec3 sum = textureLod(finer, TexCoords, 0.0).rgb * 4.0;
    sum += textureLod(finer, TexCoords + texel * vec2(-1.0, -1.0), 0.0).rgb;
    sum += textureLod(finer, TexCoords + texel * vec2(1.0, -1.0), 0.0).rgb;
    sum += textureLod(finer, TexCoords + texel * vec2(-1.0, 1.0), 0.0).rgb;
    sum += textureLod(finer, TexCoords + texel * vec2(1.0, 1.0), 0.0).rgb;
    FragColor = vec4(sum / 8.0, 1.0);
}
