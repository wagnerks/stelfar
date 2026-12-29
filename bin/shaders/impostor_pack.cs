#version 450 core
#include "sfe.glsl"
#include "sfe_impostor_steps.glsl"
#include "sfe_impostor.glsl"
// A shape's place in the atlas from its bake (SceneImpostors), packed as the atlas keeps it, every level of it at once, into
// the texels of `blocks` SceneImpostors copies into the place, a texel a block of 4 x 4: each texel the bake's texels under
// it, a frame's from the bake's layer of that frame -- how much of them is covered, and the sums of what is there over all
// of them (so every value but the coverage is times it: impostor.fs divides a filtered read back by the coverage it read);
// its part the part of the covered texel nearest its middle, a texel with nothing of the shape any its block has. No
// frame's side is less than a block's at any level, so no block holds two frames' texels.
// A work group a square of kTile texels of the bake: its threads read it once, an even share each, into the texels of the
// place's finest level, and then pack a block each, the coarser levels' texels taken from those.
layout(local_size_x = 8, local_size_y = 8) in;

layout(SFE_SET(0, 0)) uniform sampler2DArray bakeColour;
layout(SFE_SET(0, 1)) uniform sampler2DArray bakeShape;
layout(SFE_SET(0, 2)) uniform sampler2DArray bakeSurface;
layout(SFE_SET(0, 3), rgba32ui) uniform writeonly uimage2D blocks;

SFE_PUSH_BLOCK ImpostorPack {
    SfeImpostorPack pack;
};

const uint kThreads = 8u;                            // along a side
const uint kTile = kSfeImpostorPackTile;             // the bake's texels a group reads, along a side
const uint kShare = kTile / kThreads;                // a thread's of them
const uint kFinest = kTile / 2u;                     // the finest level's texels there, at the most (two of the bake's to one)
// Those texels, row by row, as halves: the colour and its cover, the shape, the surface and the part (-1: nothing there).
shared uvec2 sColour[kFinest * kFinest];
shared uvec2 sShape[kFinest * kFinest];
shared uvec2 sSurface[kFinest * kFinest];

uvec2 packed4(vec4 v) {
    return uvec2(packHalf2x16(v.xy), packHalf2x16(v.zw));
}
vec4 unpacked4(uvec2 v) {
    return vec4(unpackHalf2x16(v.x), unpackHalf2x16(v.y));
}

// The atlas's colour's format keeps it in sRGB.
float toSrgb(float v) {
    return v <= 0.0031308 ? v * 12.92 : 1.055 * pow(v, 1.0 / 2.4) - 0.055;
}

// The block each thread packs, a picture of it at a time, in the group's memory: in an array of the thread's own, which is
// read by a number told only as it runs, the driver keeps room for every thread the device can have at once -- a hundred
// MiB of the card from the moment the shader is made, whether it runs or not.
shared uvec2 sTexels[kThreads * kThreads * 16u];
#define SFE_BC7_TEXEL(i) unpacked4(sTexels[gl_LocalInvocationIndex * 16u + (i)])
#include "sfe_bc7.glsl"

const uint kColour = 0u;
const uint kShape = 1u;
const uint kSurface = 2u;

// The texels of a block of a level into sTexels, a picture's, from the finest level's, `across` texels of that a group's
// side. Whether there is anything of the shape in them.
bool gather(uvec2 block, uint level, uint across, uint picture) {
    uint under = 1u << level;
    float share = 1.0 / float(under * under);
    float middle = float(under) * 0.5;
    bool covered = false;
    for (uint t = 0u; t < 16u; ++t) {
        uvec2 first = (block * 4u + uvec2(t & 3u, t >> 2u)) * under;
        vec4 value = vec4(0.0);
        float part = -1.0;
        float nearest = 1e30;
        for (uint y = 0u; y < under; ++y) {
            for (uint x = 0u; x < under; ++x) {
                uint at = first.x + x + (first.y + y) * across;
                vec4 c = unpacked4(sColour[at]);
                if (c.a <= 0.0) {
                    continue;
                }
                covered = true;
                if (picture == kColour) {
                    value += c;
                }
                else if (picture == kShape) {
                    value += unpacked4(sShape[at]);
                }
                else {
                    vec4 s = unpacked4(sSurface[at]);
                    value.rgb += s.rgb;
                    vec2 off = vec2(float(x), float(y)) + 0.5 - middle;
                    float d = dot(off, off);
                    if (d < nearest) {
                        nearest = d;
                        part = s.a;
                    }
                }
            }
        }
        value *= share;
        if (picture == kColour) {
            value.rgb = vec3(toSrgb(value.r), toSrgb(value.g), toSrgb(value.b));
        }
        value *= 255.0;
        if (picture == kSurface) {
            value.a = part;
        }
        sTexels[gl_LocalInvocationIndex * 16u + t] = packed4(value);
    }
    return covered;
}

// A block of a level, packed and written, all three pictures of it.
void packBlock(uvec2 block, uint level, uint across) {
    // Where SceneImpostors takes the level's from (levelBlocks): the finest first, the coarser beside it one under another.
    uvec2 corner = uvec2(level == 0u ? 0u : pack.apart, 0u);
    for (uint l = 1u; l < level; ++l) {
        corner.y += pack.apart >> l;
    }
    ivec2 to = ivec2(corner + gl_WorkGroupID.xy * (across >> level) / 4u + block);
    for (uint picture = 0u; picture < 3u; ++picture) {
        if (!gather(block, level, across, picture)) {
            // Nothing of the shape in the block, as in most round a tree's: zeros, laid along one line (sfeBc7Put6).
            sfeBc7Words = uvec4(64u, 0u, 0u, 0u);
        }
        else if (picture == kSurface) {
            sfeBc7PackMarked();
        }
        else {
            sfeBc7Pack();
        }
        imageStore(blocks, to + ivec2(0, int(picture * pack.apart)), sfeBc7Words);
    }
}

void main() {
    uint under = pack.bakeTexels / pack.frameTexels;
    uint across = kTile / under;
    uvec2 tile = gl_WorkGroupID.xy * kTile;
    uvec2 cell = tile / pack.bakeTexels;
    int frame = int(cell.x + cell.y * kSfeImpostorFrames);
    uvec2 base = tile % pack.bakeTexels;
    // The finest level's texels: whole ones to a thread, `under` of the bake's texels a side each, kShare at the most.
    uint own = kShare / under;
    float share = 1.0 / float(under * under);
    float middle = float(under) * 0.5;
    for (uint i = 0u; i < own * own; ++i) {
        uvec2 texel = gl_LocalInvocationID.xy * own + uvec2(i % own, i / own);
        vec4 colour = vec4(0.0);
        vec4 shape = vec4(0.0);
        vec3 surface = vec3(0.0);
        float part = -1.0;
        float nearest = 1e30;
        for (uint y = 0u; y < under; ++y) {
            for (uint x = 0u; x < under; ++x) {
                ivec3 at = ivec3(base + texel * under + uvec2(x, y), frame);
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
        uint to = texel.x + texel.y * across;
        sColour[to] = packed4(colour * share);
        sShape[to] = packed4(shape * share);
        sSurface[to] = packed4(vec4(surface * share, part));
    }
    barrier();
    // The blocks of every level, the finest level's first, dealt out to the threads round by round.
    uint mine = gl_LocalInvocationIndex;
    uint before = 0u;
    for (uint level = 0u; level < pack.levels; ++level) {
        uint side = (across >> level) / 4u;
        uint count = side * side;
        for (; mine < before + count; mine += kThreads * kThreads) {
            uint at = mine - before;
            packBlock(uvec2(at % side, at / side), level, across);
        }
        before += count;
    }
}
