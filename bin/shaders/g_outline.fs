#version 450 core
#include "sfe.glsl"
#include "sfe_outline.glsl"
// What deferred_shading.fs adds of the outline: b the glow round the mask, 0 on the mask itself; g the mask.

layout(location = 0) in vec2 TexCoord;
layout(location = 0) out vec4 gOutlines;

layout(SFE_SET(0, 27)) uniform sampler2D gOutlinesP;

void main() {
    vec2 texSize = textureSize(gOutlinesP, 0).xy;
    float mask = texture(gOutlinesP, TexCoord).g;

    float glow = 0.0;
    float count = 0.0;
    for (int i = -kSfeGlowTaps; i <= kSfeGlowTaps; ++i) {
        for (int j = -kSfeGlowTaps; j <= kSfeGlowTaps; ++j) {
            vec2 pos = TexCoord + vec2(i, j) / texSize * kSfeGlowStep;
            if (pos.x < 0.0 || pos.x > 1.0 || pos.y < 0.0 || pos.y > 1.0) {
                continue;
            }
            glow += texture(gOutlinesP, pos).g;
            count += 0.5;
        }
    }
    glow /= count;
    if (mask > 0.0) {
        glow = 0.0;
    }
    gOutlines = vec4(0.0, mask, glow, 0.0);
}
