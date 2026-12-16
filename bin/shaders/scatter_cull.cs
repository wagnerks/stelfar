#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
#include "sfe_scene_cull.glsl"
// ScatterPass's things, sorted on the GPU each frame into the lists it draws: the eye's, by shape and level, and each
// shadow cascade's that takes them, by shape and level, from the chunks round the camera held in the pool. Each kind out
// to its reach by how big it looks (Scatter/reachPixels), shown as the application says (sfeUserScatterShown), thinned
// past its full (Scatter/fullPixels) and grown for the ones left out, shrinking away towards its reach; those out of the
// eye's sight kept for the shadows alone; each cascade's only those whose bounds are on its map and tall enough in its
// texels to show there.
//
// In four steps, each a dispatch: 0 the counts cleared; 1 each list's things counted, a workgroup a chunk; 2 one
// workgroup lays the lists one after the other in `sorted` (after the far ones on the skyline the CPU made), copies those
// there and writes each list's draws, those with things in them, in the order they are drawn; 3 each thing put in its
// lists, a workgroup a chunk. Within a list the things go in whatever order they come.
layout(local_size_x = 256) in;

layout(SFE_SET(0, 1), std430) readonly buffer ScatterModels {
    SfeScatterModel models[];
};
layout(SFE_SET(0, 2), std430) readonly buffer ScatterPool {
    SfeScatterPlaced pool[];
};

// Mirrors ScatterPass::CullHead.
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
// The head, then each chunk drawn (x its first thing in the pool, y how many it has room for, z the cascades it is in, a
// bit each, w its slot: how many it holds, slotCounts), then each shape's far ones (first, count) two shapes a word, then
// the far ones, two words each.
layout(SFE_SET(0, 3), std430) readonly buffer ScatterFrame {
    SfeScatterCullHead head;
    uvec4 words[];
} frame;

// The counts by key, then where each key's things start in `sorted` (the cursor as they are put there), then the
// numbers (kStat*).
layout(SFE_SET(0, 4), std430) coherent buffer ScatterLists {
    uint lists[];
};
// Each list's count of draws (kListCounts of them), then the lists' draws, five words each.
layout(SFE_SET(0, 5), std430) writeonly buffer ScatterCommands {
    uint commandWords[];
};
layout(SFE_SET(0, 6), std430) writeonly buffer ScatterSorted {
    SfeScatterPlaced sorted[];
};
// The numbers, for the CPU to read when the frame slot comes round again.
layout(SFE_SET(0, 7), std430) writeonly buffer ScatterReadback {
    uint readback[];
};
// How many things each of the pool's slots holds (scatter_place.cs).
layout(SFE_SET(0, 8), std430) readonly buffer ScatterSlotCounts {
    uint slotCounts[];
};
layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};

SFE_PUSH_BLOCK ScatterCullStep {
    uvec4 step; // x which (0 clear, 1 count, 2 lay out, 3 put), y words to clear, z the places `sorted` has room for
} cull;

#include "sfe_user_scatter_shown.glsl"

const uint kListCounts = 64u;
const uint kStats = 32u;
const uint kStatShadowTriangles = 17u;
const uint kStatPlaces = 18u; // the places in `sorted` all told, the far ones' with them (scatter_pose.cs takes them)
const uint kLevels = 3u;
const uint kRunLevels = 4u;   // and the far ones' run, drawn at the coarsest

uint keys() { return frame.head.lists.y; }
uint shapeCount() { return frame.head.counts.y; }

// Where a kind is drawn by how big it looks (Scatter::reach): out to its reach, fewer of it past full.
float reachOf(SfeScatterModel model) {
    return model.seen.x * model.seen.y * frame.head.eye.w / max(frame.head.pixels.x, 1e-3);
}
// A model of a layer that tiles the ground (measure.z) is whole out to its reach: none of it thins.
float fullOf(SfeScatterModel model) {
    if (model.measure.z > 0.5) {
        return reachOf(model);
    }
    return min(model.seen.x * frame.head.eye.w / max(frame.head.pixels.y, 1e-3), reachOf(model));
}

// The ball a thing stays in, swaying in the wind: round halfway up it, as far as its farthest point and as far again as
// the vertices can move one -- pushed or laid over by the application by about its height, leant by the wind by at most
// 1.92 times the wind's strength times its sway times its height squared. One that tiles the ground keeps its spread
// whatever its scale (its height alone), so its farthest point is no nearer than at scale 1.
vec4 bounds(SfeScatterPlaced placed, SfeScatterModel model) {
    float height = model.measure.x * placed.posScale.w;
    float wind = frame.head.more.y * model.seen.w;
    float spread = model.measure.z > 0.5 ? max(placed.posScale.w, 1.0) : placed.posScale.w;
    return vec4(placed.posScale.x, placed.posScale.y + 0.5 * height, placed.posScale.z,
        model.measure.y * spread + 2.2 * height + 1.92 * wind * height * height);
}

struct Kept {
    SfeScatterPlaced placed;
    uint model;
    uint level;
    bool hidden;
    uint zone;
    float thinned; // how far past its full its thinning took it, the square of the distance over the full (1 none)
};

// Whether the thing is drawn at all, and how.
bool keep(SfeScatterPlaced placed, out Kept kept) {
    kept.placed = placed;
    kept.model = placed.bits & 0xffffu;
    kept.level = 0u;
    kept.hidden = false;
    kept.zone = 0u;
    kept.thinned = 1.0;
    SfeScatterModel model = models[kept.model];
    vec2 off = placed.posScale.xz - frame.head.eye.xz;
    float d2 = dot(off, off);
    float reach = reachOf(model);
    if (d2 > reach * reach) {
        return false;
    }
    if (!sfeUserScatterShown(sfeScatterThingOf(placed, model))) {
        return false;
    }
    float full = fullOf(model);
    if (d2 > full * full) {
        float scale = sfeScatterThinned(placed.more.z, d2, full, model.seen.z);
        if (scale <= 0.0) {
            return false;
        }
        kept.placed.posScale.w *= scale;
        kept.thinned = d2 / (full * full);
    }
    float fadeFrom = reach * frame.head.more.x;
    float d = sqrt(d2);
    kept.placed.posScale.w *= 1.0 - smoothstep(fadeFrom, reach, d);
    if (kept.placed.posScale.w <= 0.0) {
        return false;
    }
    // Its level by how big it looks as it is grown: its height in pixels on a screen 1080 lines high. One that tiles the
    // ground by its own height, whatever its scale: its blades are as wide however tall it is put, and a short one drawn by
    // its fewest cards, widened, would lay broad leaves over the ground.
    float height = model.measure.x * (model.measure.z > 0.5 ? 1.0 : kept.placed.posScale.w);
    vec3 toEye = placed.posScale.xyz + vec3(0.0, 0.5 * height, 0.0) - frame.head.eye.xyz;
    float pixels = height * frame.head.eye.w / max(length(toEye), 0.01);
    kept.level = pixels >= frame.head.pixels.z ? 0u : pixels >= frame.head.pixels.w ? 1u : 2u;
    vec4 b = bounds(kept.placed, model);
    for (int i = 0; i < 6; ++i) {
        vec4 f = frame.head.faces[i];
        if (sfeSceneSphereOutsidePlane(b.x, b.y, b.z, b.w, f.x, f.y, f.z, f.w)) {
            kept.hidden = true;
            break;
        }
    }
    kept.zone = d > fadeFrom ? 5u : d > full ? 4u : 1u + kept.level;
    return true;
}

// Whether the thing's bounds are on cascade `s`'s map, across the light (its projection is orthographic).
bool onMap(vec4 b, uint s) {
    float perMetre = frame.head.perMetre[s / 4u][s % 4u];
    float off = 1.0 + b.w * perMetre;
    vec4 x = frame.head.rowX[s];
    vec4 y = frame.head.rowY[s];
    return abs(dot(x.xyz, b.xyz) + x.w) <= off && abs(dot(y.xyz, b.xyz) + y.w) <= off;
}

// How far a thing's shadow is followed along the light, metres, at the lowest sun (castsSeen).
const float kShadowSweepMost = 30.0;

// Whether the thing's shadow can fall where the eye sees, for a cascade drawn for this frame's view alone (a kept one is
// read after the eye has turned: every thing on its map). A thing stands on the ground, and its shadow ends there: its
// bounds swept along the light as far as it takes to drop twice their height, no further than kShadowSweepMost, meet
// the eye's view widened by more.w. The cascades round the eye took every blade on their maps -- behind the eye and
// beside the view, more than half of them -- for shadows nothing looks at.
bool castsSeen(vec4 b) {
    if (frame.head.more.w < 0.0) {
        return true;
    }
    vec3 travel = frame.head.light.xyz;
    vec3 end = b.xyz + travel * min(4.0 * b.w / max(-travel.y, 0.1), kShadowSweepMost);
    float reach = b.w + frame.head.more.w;
    for (int i = 0; i < 6; ++i) {
        vec4 f = frame.head.faces[i];
        if (max(dot(f.xyz, b.xyz), dot(f.xyz, end)) + f.w < -reach) {
            return false;
        }
    }
    return true;
}

uint eyeKey(uint shape, uint level, bool hidden) {
    return (shape * kLevels + level) * 2u + (hidden ? 1u : 0u);
}

uint shadowKey(uint s, uint shape, uint level) {
    return shapeCount() * kLevels * 2u + s * shapeCount() * kLevels + shape * kLevels + level;
}

shared uint zoneCount[8];
shared uint zoneTriangles[8];
shared uint sums[256];
shared uint total;

// The exclusive prefix sum of `value` over the workgroup; `total` the whole.
uint scan(uint value) {
    uint t = gl_LocalInvocationID.x;
    sums[t] = value;
    barrier();
    for (uint step = 1u; step < 256u; step <<= 1u) {
        uint add = t >= step ? sums[t - step] : 0u;
        barrier();
        sums[t] += add;
        barrier();
    }
    uint before = sums[t] - value;
    if (t == 255u) {
        total = sums[255];
    }
    barrier();
    return before;
}

void writeCommand(uint at, uint indexCount, uint instances, uint firstIndex, uint firstVertex, uint firstInstance) {
    uint w = kListCounts + at * 5u;
    commandWords[w] = indexCount;
    commandWords[w + 1u] = instances;
    commandWords[w + 2u] = firstIndex;
    commandWords[w + 3u] = firstVertex;
    commandWords[w + 4u] = firstInstance;
}

// Where list `list`'s draws start, in draws: the eye's two (the cards, then the solid ones), each four runs a shape;
// then each cascade's two, three levels a shape.
uint listStart(uint list) {
    uint rest = frame.head.lists.x;
    uint all = shapeCount();
    if (list == 0u) {
        return 0u;
    }
    if (list == 1u) {
        return rest * kRunLevels;
    }
    uint s = (list - 2u) / 2u;
    return all * kRunLevels + s * all * kLevels + ((list & 1u) != 0u ? rest * kLevels : 0u);
}

void sortChunk(bool put) {
    uint t = gl_LocalInvocationID.x;
    uvec4 chunk = frame.words[gl_WorkGroupID.x];
    uint cascades = frame.head.counts.z;
    bool zones = (frame.head.counts.w & 1u) != 0u;
    if (!put) {
        if (t < 8u) {
            zoneCount[t] = 0u;
            zoneTriangles[t] = 0u;
        }
        barrier();
    }
    // As many as its slot holds, no more than it has room for.
    uint held = min(chunk.y, slotCounts[chunk.w]);
    for (uint i = t; i < held; i += 256u) {
        Kept kept;
        if (!keep(pool[chunk.x + i], kept)) {
            continue;
        }
        SfeScatterModel model = models[kept.model];
        uint firstShape = model.more.x;
        uint shapesOf = model.more.y;
        // One out of the eye's sight goes into the cascades' lists alone.
        if (!kept.hidden) {
            SfeScatterPlaced shown = kept.placed;
            if (zones) {
                shown.more.y += 10.0 * float(kept.zone);
            }
            uint triangles = 0u;
            for (uint p = firstShape; p < firstShape + shapesOf; ++p) {
                uint key = eyeKey(p, kept.level, false);
                if (put) {
                    uint at = atomicAdd(lists[keys() + key], 1u);
                    if (at < cull.step.z) {
                        sorted[at] = shown;
                    }
                }
                else {
                    atomicAdd(lists[key], 1u);
                    triangles += shapes[p].indexCount[kept.level] / 3u;
                }
            }
            if (!put) {
                atomicAdd(zoneCount[kept.zone], 1u);
                atomicAdd(zoneTriangles[kept.zone], triangles);
            }
        }
        vec4 b = bounds(kept.placed, model);
        bool seen = castsSeen(b);
        // In a map it is no finer than the eye's level, nor than its height in the map's texels asks by the maps' own rule
        // (shadowCardsTexels, shadowFewestTexels): a blade a fraction of a texel wide lays only a few texels of the many it crosses,
        // and the fewer cards its coarser levels keep, widened, lay as many. Into a map whose texels it spans too few of
        // (Scatter/shadowTexels) it casts nothing: it would lay a few texels of the many it crosses.
        float tall = model.measure.x * kept.placed.posScale.w;
        for (uint s = 0u; s < cascades; ++s) {
            if ((!seen && ((frame.head.far.y >> s) & 1u) != 0u) || ((chunk.z >> s) & 1u) == 0u) {
                continue;
            }
            float texels = tall * frame.head.texels[s / 4u][s % 4u];
            if (texels < frame.head.more.z || !onMap(b, s)) {
                continue;
            }
            // Its level in the map as in the eye's: one that tiles the ground by its own height, whatever its scale.
            float levelTexels = model.measure.z > 0.5 ? model.measure.x * frame.head.texels[s / 4u][s % 4u] : texels;
            uint byTexels = levelTexels >= frame.head.shadowPixels.x ? 0u : levelTexels >= frame.head.shadowPixels.y ? 1u : 2u;
            uint level = max(kept.level, byTexels);
            // Fewer stand for the rest in a map too, by its height in the map's texels as the eye thins them by their
            // distance (shadowFullTexels the full, the eye's fullPixels): the shadow of a few widened covers as the many
            // did, whose blades were each a fraction of a texel. Thinned no less than the eye thinned it already. One
            // that tiles the ground is never thinned: its fewer would leave holes in its shadow too.
            SfeScatterPlaced casting = kept.placed;
            float full = frame.head.shadowPixels.z;
            if (full > 0.0 && texels < full && model.measure.z < 0.5) {
                float past = full * full / (texels * texels);
                if (past > kept.thinned) {
                    float was = sfeScatterThinned(kept.placed.more.z, kept.thinned, 1.0, model.seen.z);
                    float now = sfeScatterThinned(kept.placed.more.z, past, 1.0, model.seen.z);
                    if (now <= 0.0) {
                        continue;
                    }
                    casting.posScale.w *= now / max(was, 1e-6);
                }
            }
            for (uint p = firstShape; p < firstShape + shapesOf; ++p) {
                uint shadow = shadowKey(s, p, level);
                if (put) {
                    uint at = atomicAdd(lists[keys() + shadow], 1u);
                    if (at < cull.step.z) {
                        sorted[at] = casting;
                    }
                }
                else {
                    atomicAdd(lists[shadow], 1u);
                }
            }
        }
    }
    if (!put) {
        barrier();
        uint stats = keys() * 2u;
        if (t < 8u && zoneCount[t] > 0u) {
            atomicAdd(lists[stats + t], zoneCount[t]);
            atomicAdd(lists[stats + 8u + t], zoneTriangles[t]);
        }
    }
}

void layOut() {
    uint t = gl_LocalInvocationID.x;
    uint all = keys();
    uint farOnes = frame.head.far.x;
    // Each key's start: the lists one after the other in the keys' order, after the far ones.
    uint per = (all + 255u) / 256u;
    uint from = min(t * per, all);
    uint to = min(from + per, all);
    uint sum = 0u;
    for (uint k = from; k < to; ++k) {
        sum += lists[k];
    }
    uint at = scan(sum) + farOnes;
    for (uint k = from; k < to; ++k) {
        lists[all + k] = at;
        at += lists[k];
    }
    // The last thread's end is the end of them all.
    if (t == 255u) {
        lists[all * 2u + kStatPlaces] = at;
    }
    memoryBarrierBuffer();
    barrier();

    // Each list's draws with things in them, in the order they are drawn.
    uint rest = frame.head.lists.x;
    uint shapesAll = shapeCount();
    uint cascades = frame.head.counts.z;
    uint shadowTriangles = 0u;
    for (uint list = 0u; list < 2u + 2u * cascades; ++list) {
        bool eye = list < 2u;
        bool solidList = (list & 1u) != 0u;
        uint levels = eye ? kRunLevels : kLevels;
        uint entries = (solidList ? shapesAll - rest : rest) * levels;
        uint start = listStart(list);
        uint written = 0u;
        for (uint base = 0u; base < entries; base += 256u) {
            uint e = base + t;
            uint instances = 0u;
            uint first = 0u;
            uint drawn = 0u;
            uint shape = 0u;
            if (e < entries) {
                uint place = (solidList ? rest : 0u) + e / levels;
                uint level = e % levels;
                shape = shapes[place].indexCount.w;
                if (eye && level == kLevels) {
                    // The far ones, the CPU's.
                    uvec4 pair = frame.words[frame.head.lists.z + shape / 2u];
                    uvec2 range = (shape & 1u) != 0u ? pair.zw : pair.xy;
                    first = range.x;
                    instances = range.y;
                    drawn = kLevels - 1u;
                }
                else if (eye) {
                    uint key = eyeKey(shape, level, false);
                    instances = lists[key];
                    first = lists[all + key];
                    drawn = level;
                }
                else {
                    uint key = shadowKey((list - 2u) / 2u, shape, level);
                    instances = lists[key];
                    first = lists[all + key];
                    // A model of cards into a shadow no finer than its biggest cards alone: its cut-out outline is all
                    // that shows. A solid one's as it is drawn.
                    drawn = shapes[shape].shape.z > 0.5 ? level : max(level, 1u);
                    shadowTriangles += instances * (shapes[shape].indexCount[drawn] / 3u);
                }
            }
            uint live = instances > 0u ? 1u : 0u;
            uint place = scan(live);
            if (live != 0u) {
                SfeScatterShape p = shapes[shape];
                writeCommand(start + written + place, p.indexCount[drawn], instances, p.firstIndex[drawn], p.firstIndex.w, first);
            }
            written += total;
            barrier();
        }
        if (t == 0u) {
            commandWords[list] = written;
        }
    }

    // The far ones where their draws say.
    uint farFrom = frame.head.lists.w;
    for (uint i = t; i < farOnes; i += 256u) {
        uvec4 a = frame.words[farFrom + i * 2u];
        uvec4 b = frame.words[farFrom + i * 2u + 1u];
        sorted[i] = SfeScatterPlaced(uintBitsToFloat(a), uintBitsToFloat(b.xyz), b.w);
    }

    // The numbers for the CPU.
    uint stats = all * 2u;
    sum = scan(shadowTriangles);
    if (t == 0u) {
        lists[stats + kStatShadowTriangles] = total;
    }
    memoryBarrierBuffer();
    barrier();
    if (t < kStats) {
        readback[t] = lists[stats + t];
    }
}

void main() {
    uint which = cull.step.x;
    if (which == 0u) {
        uint i = gl_GlobalInvocationID.x;
        if (i < cull.step.y) {
            lists[i] = 0u;
        }
    }
    else if (which == 1u) {
        sortChunk(false);
    }
    else if (which == 2u) {
        layOut();
    }
    else {
        sortChunk(true);
    }
}
