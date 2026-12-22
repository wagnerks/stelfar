#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
// ScatterPass's things placed on the GPU, a chunk of a layer at a time, into the chunk's slot of the pool: a cell of the
// layer's grid a thread, each growing what the application's hook (sfeUserScatterGrow) puts there. Nothing is left for
// the CPU to work out cell by cell: a chunk new to the reach costs a dispatch, however fast the eye goes.
//
// Two steps, each a dispatch: 0 each job's slot emptied, a thread a job; 1 the cells grown, a workgroup row of cells by
// job. The things go into the slot in whatever order they come; each slot's count says how many there are. A chunk far
// off (its band, Render::ScatterRules::band) keeps only the things the thinning can keep there.
layout(local_size_x = 64) in;

layout(SFE_SET(0, 1), std430) readonly buffer ScatterModels {
    SfeScatterModel models[];
};
layout(SFE_SET(0, 2), std430) writeonly buffer ScatterPool {
    SfeScatterPlaced pool[];
};

layout(SFE_SET(0, 3), std430) readonly buffer ScatterPlace {
    uvec4 head; // x jobs; y metres a chunk is along a side, as bits
    SfeScatterJob jobs[];
} place;
// x the layers' count; then each layer two rows -- (spacing, cells a side, perCell, the smallest size its kinds are seen
// as) as bits and (its first kind, its kinds, its index, 0) -- then each kind a row: its first model, its models, the
// height its tallest stands as bits, its layer.
layout(SFE_SET(0, 4), std430) readonly buffer ScatterLayers {
    uvec4 layerWords[];
};
// ScatterPass::Footprint, two vec4s each: (x, z, alongX), (alongZ, half).
layout(SFE_SET(0, 5), std430) readonly buffer ScatterFootprints {
    vec4 footprints[];
};
layout(SFE_SET(0, 6), std430) readonly buffer ScatterFootprintOf {
    uint footprintOf[];
};
// How many things each slot holds.
layout(SFE_SET(0, 7), std430) coherent buffer ScatterCounts {
    uint counts[];
};
// The application's map of the field (sfeUserScatterMap), as baked.
layout(SFE_SET(0, 18)) uniform sampler2D scatterMap;

SFE_PUSH_BLOCK ScatterPlaceStep {
    uvec4 step; // x which (0 empty the slots, 1 grow); y Scatter/reachPixels, z Scatter/fullPixels, as bits
} placeStep;

// A cell the grow hook is handed: where it is, which layer's, and what it has put so far.
struct SfeScatterCell {
    uint layer;
    ivec2 grid;    // its indices on the layer's grid, the whole world over: (0, 0) the cell at the world's origin
    float spacing; // metres between the cells
    vec2 corner;   // world x and z of its corner, the lowest of both
    uint job;
    uint put;      // things it has put
};

uint sfeScatterLayers() { return layerWords[0].x; }
uint sfeScatterKinds(uint layer) { return layerWords[2u + layer * 2u].y; }
uvec4 sfeScatterKindRow(uint layer, uint kind) {
    return layerWords[1u + sfeScatterLayers() * 2u + layerWords[2u + layer * 2u].x + kind];
}
// Kind `kind` of `layer`'s first model and how many it has.
uint sfeScatterKindFirst(uint layer, uint kind) { return sfeScatterKindRow(layer, kind).x; }
uint sfeScatterKindCount(uint layer, uint kind) { return sfeScatterKindRow(layer, kind).y; }
// Metres its tallest model stands at scale 1.
float sfeScatterKindHeight(uint layer, uint kind) { return uintBitsToFloat(sfeScatterKindRow(layer, kind).z); }
// Metres model `model` stands at scale 1.
float sfeScatterModelHeight(uint model) { return models[model].measure.x; }

// A random number 0..1 of the cell's own, by `salt`: the same each time it is grown.
float sfeScatterRandom(SfeScatterCell cell, uint salt) {
    return sfeScatterCellRandom(cell.grid.x, cell.grid.y, salt);
}
uint sfeScatterHash(SfeScatterCell cell, uint salt) {
    return sfeScatterCellHash(cell.grid.x, cell.grid.y, salt);
}
// The cell's middle, world x and z: where a layer that tiles the ground (Scatter::Layer::tiles) puts its thing.
vec2 sfeScatterMiddle(SfeScatterCell cell) {
    return cell.corner + 0.5 * cell.spacing;
}
// A point of the cell's own, world x and z, by two salts.
vec2 sfeScatterPoint(SfeScatterCell cell, uint saltX, uint saltZ) {
    return cell.corner + vec2(sfeScatterRandom(cell, saltX), sfeScatterRandom(cell, saltZ)) * cell.spacing;
}
// One of kind `kind`'s models, by a random number of the cell's (`salt`).
uint sfeScatterModel(SfeScatterCell cell, uint kind, uint salt) {
    uint count = max(sfeScatterKindCount(cell.layer, kind), 1u);
    return sfeScatterKindFirst(cell.layer, kind) + sfeScatterHash(cell, salt) % count;
}
// The field's own coordinates (x/z from its middle) of world x and z, and whether they are on it.
vec2 sfeScatterLocal(vec2 world) {
    return world - scatter.field.xz;
}
bool sfeScatterOnField(vec2 local) {
    float halfSize = scatter.field.w * 0.5;
    return abs(local.x) < halfSize && abs(local.y) < halfSize;
}
// The application's map at `local`, going between its four texels round it: read by the one texel the point falls in, a
// texel's numbers held over the whole of it, and what grows by them -- a lawn tiled by them most -- ended along its
// texels' sides, in squares as wide as a texel (Scatter::Layer::tiles at the edge of a meadow on sand).
vec4 sfeScatterMap(vec2 local) {
    ivec2 side = textureSize(scatterMap, 0);
    vec2 at = (local + scatter.field.w * 0.5) / scatter.field.w * vec2(side) - 0.5;
    ivec2 low = ivec2(floor(at));
    vec2 f = at - vec2(low);
    ivec2 most = side - 1;
    vec4 a = texelFetch(scatterMap, clamp(low, ivec2(0), most), 0);
    vec4 b = texelFetch(scatterMap, clamp(low + ivec2(1, 0), ivec2(0), most), 0);
    vec4 c = texelFetch(scatterMap, clamp(low + ivec2(0, 1), ivec2(0), most), 0);
    vec4 d = texelFetch(scatterMap, clamp(low + ivec2(1, 1), ivec2(0), most), 0);
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}
// Whether world x, z is under a prop the things keep off (a model with a collider, ScatterPass::findProps).
bool sfeScatterCovered(SfeScatterCell cell, vec2 world) {
    SfeScatterJob job = place.jobs[cell.job];
    for (uint i = 0u; i < job.footCount; ++i) {
        uint f = footprintOf[job.footFirst + i];
        vec4 a = footprints[f * 2u];
        vec4 b = footprints[f * 2u + 1u];
        vec2 d = world - a.xy;
        if (abs(dot(d, a.zw)) < b.z && abs(dot(d, b.xy)) < b.w) {
            return true;
        }
    }
    return false;
}

// ScatterRules::worthPlacing, by the job's band: a kind's full and reach against the layer's least full, which a band's
// distances go by, are its size against that and the reach's pixels against the full's (both as many times over at any
// screen).
bool sfeScatterWorth(SfeScatterCell cell, uint model, float lot) {
    uint band = place.jobs[cell.job].band;
    if (band == 0u) {
        return true;
    }
    float least = max(uintBitsToFloat(layerWords[1u + cell.layer * 2u].w), 1e-4);
    SfeScatterModel m = models[model];
    float from = exp2(float(band));
    float full = m.seen.x / least;
    float reach = m.seen.x * m.seen.y / least * uintBitsToFloat(placeStep.step.z) / max(uintBitsToFloat(placeStep.step.y), 1e-3);
    if (reach < from) {
        return false;
    }
    float share = full / max(from, full);
    return lot <= 1.33 * share * share;
}

// A thing put in the cell: rooted at `root` (world), `scale` times its model's size, turned `yaw` radians about the up,
// its colour times `shade`, model `model`, a word of the application's (16 bits) its hooks get back. Its lot, which of
// them the thinning keeps far off and its sway's phase, is the engine's: a random number of the cell's and of how many it
// has put.
void sfeScatterPut(inout SfeScatterCell cell, vec3 root, float scale, float yaw, float shade, uint model, uint word) {
    float lot = sfeScatterRandom(cell, 977u + cell.put * 131u);
    ++cell.put;
    if (scale <= 0.0 || !sfeScatterWorth(cell, model, lot)) {
        return;
    }
    SfeScatterJob job = place.jobs[cell.job];
    uint at = atomicAdd(counts[job.slot], 1u);
    if (at < job.room) {
        SfeScatterPlaced placed;
        placed.posScale = vec4(root, scale);
        placed.more = vec3(yaw, shade, lot);
        placed.bits = (model & 0xffffu) | (word << 16u);
        pool[job.first + at] = placed;
    }
}

#include "sfe_user_scatter_grow.glsl"

void main() {
    uint jobs = place.head.x;
    if (placeStep.step.x == 0u) {
        uint j = gl_GlobalInvocationID.x;
        if (j < jobs) {
            counts[place.jobs[j].slot] = 0u;
        }
        return;
    }
    uint j = gl_WorkGroupID.y;
    if (j >= jobs) {
        return;
    }
    SfeScatterJob job = place.jobs[j];
    uvec4 row = layerWords[1u + job.layer * 2u];
    int cells = int(uintBitsToFloat(row.y));
    uint c = gl_GlobalInvocationID.x;
    if (c >= uint(cells * cells)) {
        return;
    }
    SfeScatterCell cell;
    cell.layer = job.layer;
    cell.grid = job.chunk * cells + ivec2(int(c) % cells, int(c) / cells);
    cell.spacing = uintBitsToFloat(place.head.y) / float(cells);
    cell.corner = vec2(cell.grid) * cell.spacing;
    cell.job = j;
    cell.put = 0u;
    sfeUserScatterGrow(cell);
}
