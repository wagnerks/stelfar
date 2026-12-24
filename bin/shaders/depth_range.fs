#version 450 core
#include "sfe.glsl"
// A level of the picture's depth by blocks (SSRPass), half the one before each way: x the nearest drawn under a texel, 1
// where nothing is, and y the farthest drawn, 0 where nothing is. The first level is made of the scene's depth itself, which
// has x alone.
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 0)) uniform sampler2D finer;

vec2 rangeAt(ivec2 at) {
    vec2 texel = texelFetch(finer, at, 0).xy;
    return vec2(texel.x, texel.x < 1.0 ? max(texel.x, texel.y) : 0.0);
}

void main() {
    const ivec2 at = ivec2(gl_FragCoord.xy) * 2;
    vec2 a = rangeAt(at);
    vec2 b = rangeAt(at + ivec2(1, 0));
    vec2 c = rangeAt(at + ivec2(0, 1));
    vec2 d = rangeAt(at + ivec2(1, 1));
    FragColor = vec4(min(min(a.x, b.x), min(c.x, d.x)), max(max(a.y, b.y), max(c.y, d.y)), 0.0, 1.0);
}
