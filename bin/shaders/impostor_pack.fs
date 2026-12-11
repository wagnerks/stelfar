#version 450 core
#include "sfe.glsl"
#include "sfe_impostor.glsl"
// A level of a shape's place in the atlas from its bake (SceneImpostors), drawn over that place alone (the pass's area,
// from `first`; what is beside it is another shape's): each texel the bake's texels under it, a frame's
// from the bake's layer of that frame -- how much of them is covered, and the sums of what is there over all of them (so
// every value but the coverage is times it: impostor.fs divides a filtered read back by the coverage it read); its part
// the part of the covered texel nearest its middle.
layout(SFE_SET(0, 0)) uniform sampler2DArray bakeColour;
layout(SFE_SET(0, 1)) uniform sampler2DArray bakeShape;
layout(SFE_SET(0, 2)) uniform sampler2DArray bakeSurface;

// The bake's texels along a frame's side; the place's first texel at this level (x, and y above 16 bits), and a frame's
// texels along its side at this level.
SFE_PUSH_BLOCK ImpostorPack {
    uint level;
    uint bakeTexels;
    uint first;
    uint frameTexels;
} pack;

layout(location = 0) out vec4 pColour;
layout(location = 1) out vec4 pShape;
layout(location = 2) out vec4 pSurface;

void main() {
    uint frameTexels = pack.frameTexels;
    uvec2 texel = uvec2(gl_FragCoord.xy) - uvec2(pack.first & 0xFFFFu, pack.first >> 16u);
    uvec2 cell = texel / frameTexels;
    uint frame = cell.x + cell.y * kSfeImpostorFrames;
    uvec2 inFrame = texel % frameTexels;
    uint under = pack.bakeTexels / frameTexels;
    ivec2 first = ivec2(inFrame * under);
    float middle = float(under) * 0.5;
    vec4 colour = vec4(0.0);
    vec4 shape = vec4(0.0);
    vec3 surface = vec3(0.0);
    float part = 0.0;
    float nearest = 1e30;
    for (uint y = 0u; y < under; ++y) {
        for (uint x = 0u; x < under; ++x) {
            ivec3 at = ivec3(first + ivec2(x, y), int(frame));
            vec4 c = texelFetch(bakeColour, at, 0);
            if (c.a <= 0.0) {
                continue;
            }
            colour += c;
            shape += texelFetch(bakeShape, at, 0);
            vec4 s = texelFetch(bakeSurface, at, 0);
            surface += s.rgb;
            vec2 off = vec2(float(x), float(y)) + 0.5 - middle;
            float d = dot(off, off);
            if (d < nearest) {
                nearest = d;
                part = s.a;
            }
        }
    }
    float count = float(under * under);
    pColour = colour / count;
    pShape = shape / count;
    pSurface = vec4(surface / count, part);
}
