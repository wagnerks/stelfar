#version 450 core
#include "sfe.glsl"

// The picture behind the glass as it is seen through it: each pixel from as far aside as all the bodies of glass over it
// throw it together (glass_bend.fs). Drawn over the picture before the glass itself; where nothing bends it stays.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D picture;
layout(SFE_SET(0, 1)) uniform sampler2D bends;

// How much more blue is bent than green, and green than red.
const float kDispersion = 0.03;

void main() {
    vec2 bend = texelFetch(bends, ivec2(gl_FragCoord.xy), 0).rg;
    if (bend == vec2(0.0)) {
        discard;
    }
    vec2 straight = gl_FragCoord.xy / vec2(textureSize(bends, 0));
    FragColor = vec4(textureLod(picture, straight + bend * (1.0 - kDispersion), 0.0).r,
        textureLod(picture, straight + bend, 0.0).g,
        textureLod(picture, straight + bend * (1.0 + kDispersion), 0.0).b, 1.0);
}
