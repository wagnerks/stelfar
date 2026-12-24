#version 450 core
#include "sfe.glsl"
#include "sfe_post.glsl"
// A level of the wide glow with all the coarser ones in it (FinalPass): its own light, and by the glow's spread theirs
// through a tent, so the glow falls off smoothly from a tight core to a wide faint edge.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D own;
layout(SFE_SET(0, 1)) uniform sampler2D coarser;

void main() {
    const vec2 texel = 1.0 / vec2(textureSize(coarser, 0));
    const float weight[3] = float[](0.25, 0.5, 0.25);
    vec3 wide = vec3(0.0);
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            wide += textureLod(coarser, TexCoords + (vec2(x, y) - 1.0) * texel, 0.0).rgb * weight[x] * weight[y];
        }
    }
    FragColor = vec4(mix(textureLod(own, TexCoords, 0.0).rgb, wide, params.glow.y), 1.0);
}
