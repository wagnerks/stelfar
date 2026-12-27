#version 450 core
#include "sfe.glsl"
#include "sfe_impostor_steps.glsl"
#include "sfe_impostor.glsl"
#include "sfe_bc7.glsl"
// A level of a shape's place in the atlas from its bake (SceneImpostors), packed as the atlas keeps it, a thread a block of
// 4 x 4 texels, into the texels of `blocks` SceneImpostors copies into the place: each texel the bake's texels under it, a
// frame's from the bake's layer of that frame -- how much of them is covered, and the sums of what is there over all of
// them (so every value but the coverage is times it: impostor.fs divides a filtered read back by the coverage it read);
// its part the part of the covered texel nearest its middle, a texel with nothing of the shape any its block has. No
// frame's side is less than a block's at any level, so no block holds two frames' texels.
layout(local_size_x = 8, local_size_y = 8) in;

layout(SFE_SET(0, 0)) uniform sampler2DArray bakeColour;
layout(SFE_SET(0, 1)) uniform sampler2DArray bakeShape;
layout(SFE_SET(0, 2)) uniform sampler2DArray bakeSurface;
layout(SFE_SET(0, 3), rgba32ui) uniform writeonly uimage2D blocks;

SFE_PUSH_BLOCK ImpostorPack {
    SfeImpostorPack pack;
};

// The atlas's colour's format keeps it in sRGB.
float toSrgb(float v) {
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

void main() {
    uvec2 block = gl_GlobalInvocationID.xy;
    uvec2 cell = block * 4u / pack.frameTexels;
    int frame = int(cell.x + cell.y * kSfeImpostorFrames);
    uvec2 corner = block * 4u % pack.frameTexels;
    uint under = pack.bakeTexels / pack.frameTexels;
    float middle = float(under) * 0.5;
    float share = 1.0 / float(under * under);
    vec4 colours[16];
    vec4 shapes[16];
    vec4 surfaces[16];
    for (uint t = 0u; t < 16u; ++t) {
        ivec2 first = ivec2((corner + uvec2(t & 3u, t >> 2u)) * under);
        vec4 colour = vec4(0.0);
        vec4 shape = vec4(0.0);
        vec3 surface = vec3(0.0);
        float part = -1.0;
        float nearest = 1e30;
        for (uint y = 0u; y < under; ++y) {
            for (uint x = 0u; x < under; ++x) {
                ivec3 at = ivec3(first + ivec2(x, y), frame);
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
                    part = floor(s.a * 255.0 + 0.5);
                }
            }
        }
        colour *= share;
        colours[t] = vec4(toSrgb(colour.r), toSrgb(colour.g), toSrgb(colour.b), colour.a) * 255.0;
        shapes[t] = shape * share * 255.0;
        surfaces[t] = vec4(surface * share * 255.0, part);
    }
    ivec2 to = ivec2(block + uvec2(pack.first & 0xFFFFu, pack.first >> 16u));
    for (uint t = 0u; t < 16u; ++t) {
        sfeBc7Texels[t] = colours[t];
    }
    sfeBc7Pack();
    imageStore(blocks, to, uvec4(sfeBc7Words[0], sfeBc7Words[1], sfeBc7Words[2], sfeBc7Words[3]));
    for (uint t = 0u; t < 16u; ++t) {
        sfeBc7Texels[t] = shapes[t];
    }
    sfeBc7Pack();
    imageStore(blocks, to + ivec2(0, int(pack.apart)), uvec4(sfeBc7Words[0], sfeBc7Words[1], sfeBc7Words[2], sfeBc7Words[3]));
    for (uint t = 0u; t < 16u; ++t) {
        sfeBc7Texels[t] = surfaces[t];
    }
    sfeBc7PackMarked();
    imageStore(blocks, to + ivec2(0, int(2u * pack.apart)), uvec4(sfeBc7Words[0], sfeBc7Words[1], sfeBc7Words[2], sfeBc7Words[3]));
}
