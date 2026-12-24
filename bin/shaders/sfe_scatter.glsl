#ifndef SFE_SCATTER_GLSL
#define SFE_SCATTER_GLSL
#include "sfe_shared.glsl"
// What ScatterPass hands its shaders (Render::Scatter): the field the things grow on, the tables of their models and
// the shapes those are drawn by, the things as they are placed and each one's pose as it is drawn. Include after sfe.glsl.
// Shared with C++: renderModule/renderPasses/ScatterPass.cpp is its home (renderModule/GpuShared.h).

const uint kSfeScatterNone = 0xffffffffu;

// The most textures the models of all layers bring (ScatterPass::kTextures).
const int kSfeScatterTextures = 16;

// A thing as it is placed, in a slot of the pool (ScatterPass.cpp). std430.
struct SfeScatterPlaced {
    vec4 posScale; // xyz where it is rooted, w its scale
    vec3 more;     // x its yaw, radians; y its shade; z its lot, 0..1 (which of them the thinning keeps, and its sway's phase)
    // Its model | its word << 16, a whole number in a lane of its own: one carried in a float's bits is a denormal float
    // there (its exponent's bits nought), which Direct3D 11's compiler treats as nought and folds away where it can tell.
    uint bits;
};

// A model: its kind's numbers, its size, its shapes. std430.
struct SfeScatterModel {
    vec4 seen;    // x metres it is seen as (Scatter::Kind::size), y how far out it stands (stands), z the most it is grown (mostGrown), w its sway
    vec4 measure; // x metres it stands at scale 1, y metres from halfway up it to its farthest point, z 1 where its layer
                  // tiles the ground (Scatter::Layer::tiles: whole out to its reach, its scale its height alone)
    uvec4 more;   // x its first shape, y how many, z its kind's word, w its layer
};

// A shape: one mesh of a model, drawn by its own draws. std430.
struct SfeScatterShape {
    vec4 shape;       // x metres it stands at scale 1, y metres from halfway up it to its farthest point, z 1 solid, of cards minus
                      // how much light comes through them (Material::translucency), w its model
    uvec4 firstIndex; // by level (every card, the biggest, the fewest); w its first vertex
    uvec4 indexCount; // by level; w the shape drawn at this place in the draw order (the solid ones after the cards)
    uvec4 textures;   // x its colour's slot of scatterTextures; y its heights', z its normals' (kSfeScatterNone none); w the heights' channel
    vec4 relief;      // x depth, metres (0 none); y where on it the mesh lies, 0..1; z edge pixels; w metres it is displaced to
    vec4 relief2;     // x the parallax's steps, y how much of the sun its heights shut out, z its roughness, w its specular
    vec4 tint;        // rgb its material's colour factor, multiplying its colour's texture (linear); w 1 where its
                      // model's scale is its height alone (Scatter::Layer::tiles), its spread its cell's
};

// Each thing's pose as it is drawn this frame (ScatterPass::kPoseBytes), the engine's and the application's
// (sfeUserScatterPose).
struct SfeScatterPose {
    vec4 rootScale; // xyz where it stands, w its scale as it is drawn
    vec4 turn;      // xy the cosine and sine of its yaw; zw of its phase: its own way across the ground
    vec4 lean;      // xy the wind's lean on it a metre up (a point h up leans by it times h squared), zw the frame before's
    vec4 look;      // rgb its colour is multiplied by; w its zone (Scatter/zones), 0 none
    vec4 user[2];   // the application's
};

// The field the things grow on and the eye (ScatterBlock).
struct SfeScatterBlock {
    vec4 field; // xyz the field's world position (its middle), w its size, metres
    vec4 grid;  // x its samples a side, y metres between them, z its lowest height, w its highest
    vec4 eye;   // xyz the camera; w pixels a metre a metre away on a screen 1080 lines high
};

// What a draw of the things is pushed: a light's view into its shadow map, or the eye's.
struct SfeScatterDraw {
    mat4 viewProj; // a light's, into a shadow map
    vec4 params;   // x 1 into a light's view; y into a shadow map the pieces a metre a relief is cut into at most (0 the eye's cut alone); z 1 the relief displaced by the tessellation;
                   // w Scatter/tileFlattest
};

// What the cull (scatter_cull.cs) is told of the frame, before its words.
struct SfeScatterCullHead {
    vec4 eye;         // xyz the camera; w pixels a metre a metre away on a screen 1080 lines high
    vec4 pixels;      // x Scatter/reachPixels, y fullPixels, z cardsPixels, w fewestPixels
    vec4 more;        // x the share of its reach a thing shrinks away from; y the wind; z Scatter/shadowTexels; w metres round the eye's view a shadow still counts in (below 0: all)
    vec4 light;       // xyz the way the light travels
    vec4 faces[6];    // the eye's view
    uvec4 counts;     // x chunks, y shapes, z cascades, w flags: 1 zones in colour
    uvec4 lists;      // x shapes drawn before the solid ones; y keys all told; z where in `words` the far ones' ranges start, w the far ones
    uvec4 far;        // x the far ones all told; y a bit for each cascade drawn for this frame's view alone
    vec4 rowX[6];     // each cascade's light's x row, and y row
    vec4 rowY[6];
    vec4 perMetre[2]; // each cascade's NDC a metre, four to a vec4
    vec4 texels[2];   // and its texels a metre
    vec4 shadowPixels; // x Scatter/shadowCardsTexels, y shadowFewestTexels, z shadowFullTexels (0 none)
};

// A chunk the place step (scatter_place.cs) grows things in.
struct SfeScatterJob {
    ivec2 chunk;    // the chunk's cell on the chunks' grid
    uint slot;      // its count's index
    uint first;     // where its slot starts in the pool
    uint room;      // how many its slot holds
    uint layer;
    uint band;
    uint footFirst; // its run of `footprintOf`
    uint footCount;
    uint pad0;
    uint pad1;
    uint pad2;
};

#ifndef SFE_SHARED_TYPES
layout(SFE_SET(0, 16), std140) uniform ScatterBlock {
    SfeScatterBlock scatter;
};

// The field's heights, a texel a sample, row by row along z (AssetsModule::heightfieldHeightsTexture).
layout(SFE_SET(0, 17)) uniform sampler2D scatterHeights;

// The field's height at `local` (x/z from its middle), on the very triangle drawn there (AssetsModule::heightfieldHeight:
// each cell split from its +x corner to its +z one), and how steep it is there (1 - the normal's y). A cell given finer
// (HeightfieldFine) is read by its own square of heights: which one in the rows under the field's, the squares after those
// (AssetsModule::heightfieldHeightsTexture).
float sfeScatterGround(vec2 local, out float slope) {
    int n = int(scatter.grid.x + 0.5);
    float step = scatter.grid.y;
    float halfSize = scatter.field.w * 0.5;
    vec2 g = clamp((local + halfSize) / step, vec2(0.0), vec2(float(n - 1) - 1e-3));
    ivec2 c = ivec2(floor(g));
    vec2 f = g - vec2(c);
    int square = textureSize(scatterHeights, 0).y > n ? int(texelFetch(scatterHeights, c + ivec2(0, n), 0).r + 0.5) : 0;
    ivec2 at[4] = ivec2[](c, c + ivec2(1, 0), c + ivec2(0, 1), c + ivec2(1, 1));
    if (square > 0) {
        int per = int(texelFetch(scatterHeights, ivec2(n - 1, n), 0).r + 0.5);
        f *= float(per);
        ivec2 s = min(ivec2(floor(f)), ivec2(per - 1));
        f -= vec2(s);
        step /= float(per);
        int first = (square - 1) * (per + 1) * (per + 1) + s.y * (per + 1) + s.x;
        int texels[4] = int[](first, first + 1, first + per + 1, first + per + 2);
        for (int k = 0; k < 4; ++k) {
            at[k] = ivec2(texels[k] % n, 2 * n + texels[k] / n);
        }
    }
    float a = texelFetch(scatterHeights, at[0], 0).r;
    float b = texelFetch(scatterHeights, at[1], 0).r;
    float d = texelFetch(scatterHeights, at[2], 0).r;
    float e = texelFetch(scatterHeights, at[3], 0).r;
    float h;
    vec2 gradient;
    if (f.x + f.y <= 1.0) {
        h = a + (b - a) * f.x + (d - a) * f.y;
        gradient = vec2(b - a, d - a) / step;
    } else {
        h = e + (d - e) * (1.0 - f.x) + (b - e) * (1.0 - f.y);
        gradient = vec2(e - d, e - b) / step;
    }
    slope = 1.0 - normalize(vec3(-gradient.x, 1.0, -gradient.y)).y;
    return h;
}

// A thing as the application's hooks see it.
struct SfeScatterThing {
    vec3 root;
    float scale;
    float yaw;
    float shade;
    float lot;    // 0..1, its own
    float phase;  // radians, its own: lot * 2 pi
    uint model;
    uint word;     // the application's, as sfeScatterPut was given it
    uint kindWord; // its kind's (Scatter::Kind::word)
    uint layer;
};


// The models' textures, as each shape's slots name them (ScatterPass::kTextures): one slot for the whole of a draw.
#define SFE_SCATTER_TEXTURES layout(SFE_SET(0, 22)) uniform sampler2D scatterTextures[kSfeScatterTextures];

// Whether a shape is drawn by its relief: solid, with heights and a depth.
bool sfeScatterRelief(SfeScatterShape shape) {
    return shape.shape.z > 0.5 && shape.textures.y != kSfeScatterNone && shape.relief.x > 0.0;
}

#define SFE_SCATTER_DRAW \
    SFE_PUSH_BLOCK ScatterDraw { \
        SfeScatterDraw draw; \
    };

SfeScatterThing sfeScatterThingOf(SfeScatterPlaced placed, SfeScatterModel model) {
    uint bits = placed.bits;
    SfeScatterThing thing;
    thing.root = placed.posScale.xyz;
    thing.scale = placed.posScale.w;
    thing.yaw = placed.more.x;
    thing.shade = placed.more.y;
    thing.lot = placed.more.z;
    // Its own phase in the gusts' flutter (scatter_pose.cs) and its own way (SfeScatterPose::turn.zw); none for one of a
    // layer that tiles the ground (Scatter::Layer::tiles), which moves as the ground under it does, the gusts' waves alone:
    // a tile of its own swaying its own way would part from the next and open a seam of ground between them.
    thing.phase = model.measure.z > 0.5 ? 0.0 : placed.more.z * 6.2831853;
    thing.model = bits & 0xffffu;
    thing.word = bits >> 16u;
    thing.kindWord = model.more.z;
    thing.layer = model.more.w;
    return thing;
}

// ScatterRules::cellHash and cellRandom.
uint sfeScatterCellHash(int x, int z, uint salt) {
    uint h = uint(x) * 73856093u ^ uint(z) * 19349663u ^ salt * 83492791u;
    h ^= h >> 13;
    h *= 0x5bd1e995u;
    h ^= h >> 15;
    return h;
}
float sfeScatterCellRandom(int x, int z, uint salt) {
    return float(sfeScatterCellHash(x, z, salt) >> 8) / 16777216.0;
}
// A random number 0..1 of a thing's own, by its lot and `salt`: the same each frame.
float sfeScatterRandom(SfeScatterThing thing, uint salt) {
    return sfeScatterCellRandom(int(floatBitsToUint(thing.lot)), int(floatBitsToUint(thing.root.x)), salt);
}

// ScatterRules::thinned.
float sfeScatterThinned(float lot, float d2, float full, float most) {
    if (d2 <= full * full) {
        return 1.0;
    }
    float keep = full * full / d2;
    float kept = keep * 1.33;
    if (lot > kept) {
        return 0.0;
    }
    return min(1.0 / sqrt(keep), most) * (1.0 - smoothstep(0.75 * kept, kept, lot));
}

// A thin card's normal on the side the eye sees it from (`toEye` towards it): mirrored over the card's edge-on plane
// into the eye's half, the same where the eye's ray runs along it and turned round only seen square on from behind.
// Turned round as soon as it was seen from behind, every blade of a field the wind bends one way flipped at once where
// the eye's rays ran along them: a straight line across the field, lit on one side of it and shaded on the other.
vec3 sfeScatterSeenSide(vec3 N, vec3 toEye) {
    vec3 V = normalize(toEye);
    return normalize(N - 2.0 * min(dot(N, V), 0.0) * V);
}

#endif
#endif
