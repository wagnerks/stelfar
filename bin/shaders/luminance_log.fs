#version 450 core
#include "sfe.glsl"
// The log of the luminance, averaged over the footprint of each texel of a small target: the first step of the
// frame's log-average brightness. g: the mean of the luminance squared, whose root is led by what is bright and takes up some
// of the picture (a face in headlights at night, which moves the mean of the log by next to nothing); held to kMost, so
// that the sun's disc or a spark, all light and no size, does not lead it.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D inputTexture;

const float kMost = 16.0;

void main() {
    // One texel of the target, in UV: the full-screen quad's coordinates change by that much per pixel.
    vec2 footprint = vec2(dFdx(TexCoords.x), dFdy(TexCoords.y));
    vec2 sum = vec2(0.0);
    for (int y = 0; y < 4; ++y) {
        for (int x = 0; x < 4; ++x) {
            vec2 offset = (vec2(x, y) + 0.5) / 4.0 - 0.5;
            vec3 c = max(texture(inputTexture, TexCoords + offset * footprint).rgb, vec3(0.0));
            float seen = dot(c, vec3(0.2126, 0.7152, 0.0722));
            sum += vec2(log(max(seen, 1e-4)), min(seen, kMost) * min(seen, kMost));
        }
    }
    FragColor = vec4(sum / 16.0, 0.0, 1.0);
}
