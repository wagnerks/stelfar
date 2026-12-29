#ifndef SFE_BC7_GLSL
#define SFE_BC7_GLSL
// 4 x 4 texels packed as a BC7 block, for a compute shader that makes a compressed picture on the device
// (RenderHardwareInterface::cmdCopyTexture takes the blocks into it). The includer sets sfeBc7Texels, each 0..255 a
// channel, as the format keeps them (an sRGB one's colour in sRGB), row by row, and takes the four words sfeBc7Pack or
// sfeBc7PackMarked leaves in sfeBc7Words.
//
// Of BC7's eight ways to lay a block two are used, those that hold an alpha: all four channels along one line in 16 steps
// (mode 6: what goes together -- a texel's cover and all that is times it), and three along a line and the fourth along one
// of its own, 4 steps each, whichever of the four it is (mode 5: a channel that goes its own way). The first is fitted;
// where it is not near enough, the second with the fourth its texels' spread tells best, and the nearer is taken.
// An includer that keeps them elsewhere (the group's shared memory) defines SFE_BC7_TEXEL(i), the i-th, before.
#ifndef SFE_BC7_TEXEL
vec4 sfeBc7Texels[16];
#define SFE_BC7_TEXEL(i) sfeBc7Texels[i]
#endif

// A line of values and each texel's place on it: the ends as the block keeps them, 0..255, the places 4 bits a texel, the
// first in the lowest, and the squares of what each texel is off by, summed.
struct SfeBc7Line {
    vec4 from;
    vec4 to;
    uint places0;
    uint places1;
    float error;
};

const uint kSfeBc7Whole = 0u;    // 7 bits a channel and one more an end shares, 16 steps (mode 6)
const uint kSfeBc7Three = 1u;    // 7 bits a channel, 4 steps (mode 5's three)
const uint kSfeBc7One = 2u;      // 8 bits, 4 steps (mode 5's fourth, in x)

// How far along the line a place is, in 64ths: BC7's own weights.
float sfeBc7Weight(uint place, uint steps) {
    return steps == 16u ? float((place * 64u + 7u) / 15u) : float((place * 64u + 1u) / 3u);
}

// An end as near `v` as the kind can keep it.
vec4 sfeBc7End(vec4 v, uint kind) {
    v = clamp(v, 0.0f, 255.0f);
    if (kind == kSfeBc7One) {
        return floor(v + 0.5f);
    }
    if (kind == kSfeBc7Three) {
        vec4 q = floor(v * (127.0f / 255.0f) + 0.5f);
        return q * 2.0f + floor(q / 64.0f);
    }
    vec4 even = clamp(floor(v * 0.5f + 0.5f), 0.0f, 127.0f) * 2.0f;
    vec4 odd = clamp(floor((v - 1.0f) * 0.5f + 0.5f), 0.0f, 127.0f) * 2.0f + 1.0f;
    vec4 a = even - v;
    vec4 b = odd - v;
    return dot(a, a) <= dot(b, b) ? even : odd;
}

// The texels' channels `of` them (1, the others 0) along the line between two ends, each at its nearest place.
SfeBc7Line sfeBc7Place(vec4 from, vec4 to, uint kind, vec4 of) {
    uint steps = kind == kSfeBc7Whole ? 16u : 4u;
    SfeBc7Line line;
    line.from = sfeBc7End(from, kind);
    line.to = sfeBc7End(to, kind);
    line.places0 = 0u;
    line.places1 = 0u;
    line.error = 0.0f;
    // How far along each texel lies, in steps: BC7's weights stand evenly but for a rounding, so its nearest place is told
    // by that and none need be tried.
    vec4 along = line.to - line.from;
    float whole = dot(along, along);
    along = whole > 0.0f ? along * (float(steps - 1u) / whole) : vec4(0.0f);
    for (uint i = 0u; i < 16u; ++i) {
        vec4 v = SFE_BC7_TEXEL(i) * of;
        uint place = uint(clamp(floor(dot(v - line.from, along) + 0.5f), 0.0f, float(steps - 1u)));
        float w = sfeBc7Weight(place, steps);
        vec4 off = floor((line.from * (64.0f - w) + line.to * w + 32.0f) / 64.0f) - v;
        line.error += dot(off, off);
        if (i < 8u) {
            line.places0 |= place << (4u * i);
        }
        else {
            line.places1 |= place << (4u * (i - 8u));
        }
    }
    return line;
}

uint sfeBc7PlaceOf(uint places0, uint places1, uint texel) {
    return texel < 8u ? (places0 >> (4u * texel)) & 15u : (places1 >> (4u * (texel - 8u))) & 15u;
}

// How the texels spread: their mean, and the squares of their channels' differences from it, each channel's times each.
struct SfeBc7Spread {
    vec4 mean;
    mat4 squares;
};
SfeBc7Spread sfeBc7SpreadOf() {
    SfeBc7Spread spread;
    spread.mean = vec4(0.0f);
    for (uint i = 0u; i < 16u; ++i) {
        spread.mean += SFE_BC7_TEXEL(i);
    }
    spread.mean = spread.mean / 16.0f;
    spread.squares = mat4(0.0f);
    for (uint i = 0u; i < 16u; ++i) {
        vec4 d = SFE_BC7_TEXEL(i) - spread.mean;
        spread.squares[0] += d * d.x;
        spread.squares[1] += d * d.y;
        spread.squares[2] += d * d.z;
        spread.squares[3] += d * d.w;
    }
    return spread;
}

// The way the channels `of` them spread most, one long, and in `most` the squares along it: none where they do not spread.
vec4 sfeBc7Way(SfeBc7Spread spread, vec4 of, out float most) {
    // From the channel that spreads most: never square to the way looked for.
    vec4 own = vec4(spread.squares[0].x, spread.squares[1].y, spread.squares[2].z, spread.squares[3].w) * of;
    float top = max(max(own.x, own.y), max(own.z, own.w));
    most = 0.0f;
    if (top < 1e-4f) {
        return vec4(0.0f);
    }
    vec4 way = (own.x == top ? spread.squares[0] : (own.y == top ? spread.squares[1] : (own.z == top ? spread.squares[2]
        : spread.squares[3]))) * of;
    for (uint i = 0u; i < 6u; ++i) {
        way = way / sqrt(max(dot(way, way), 1e-12f));
        way = vec4(dot(spread.squares[0], way), dot(spread.squares[1], way), dot(spread.squares[2], way),
            dot(spread.squares[3], way)) * of;
    }
    most = sqrt(dot(way, way));
    return way / max(most, 1e-6f);
}

// The best line of the channels `of` them: along the way they spread most, its ends then moved to where the places the
// texels took put them best, twice.
SfeBc7Line sfeBc7Fit(uint kind, SfeBc7Spread spread, vec4 of) {
    float most;
    vec4 way = sfeBc7Way(spread, of, most);
    vec4 mean = spread.mean * of;
    if (most <= 0.0f) {
        return sfeBc7Place(mean, mean, kind, of);
    }
    float lo = 1e30f;
    float hi = -1e30f;
    for (uint i = 0u; i < 16u; ++i) {
        float along = dot(SFE_BC7_TEXEL(i) - spread.mean, way);
        lo = min(lo, along);
        hi = max(hi, along);
    }
    SfeBc7Line best = sfeBc7Place(mean + way * lo, mean + way * hi, kind, of);
    uint steps = kind == kSfeBc7Whole ? 16u : 4u;
    SfeBc7Line line = best;
    for (uint round = 0u; round < 2u && best.error > 0.0f; ++round) {
        float aa = 0.0f;
        float ab = 0.0f;
        float bb = 0.0f;
        vec4 at = vec4(0.0f);
        vec4 bt = vec4(0.0f);
        for (uint i = 0u; i < 16u; ++i) {
            float b = sfeBc7Weight(sfeBc7PlaceOf(line.places0, line.places1, i), steps) / 64.0f;
            float a = 1.0f - b;
            aa += a * a;
            ab += a * b;
            bb += b * b;
            at += SFE_BC7_TEXEL(i) * a;
            bt += SFE_BC7_TEXEL(i) * b;
        }
        float det = aa * bb - ab * ab;
        if (det < 1e-4f) {
            break;
        }
        line = sfeBc7Place((at * bb - bt * ab) * of / det, (bt * aa - at * ab) * of / det, kind, of);
        if (line.error < best.error) {
            best = line;
        }
    }
    return best;
}

// The block as it is written, its bits from the lowest on.
uvec4 sfeBc7Words;
uint sfeBc7At;
void sfeBc7Put(uint value, uint bits) {
    uint word = sfeBc7At >> 5u;
    uint shift = sfeBc7At & 31u;
    // By which word it is, not by a number into them: so nothing of a thread's own is read by a number (impostor_pack.cs).
    sfeBc7Words |= uvec4(equal(uvec4(word), uvec4(0u, 1u, 2u, 3u))) * (value << shift);
    if (shift + bits > 32u) {
        sfeBc7Words |= uvec4(equal(uvec4(word + 1u), uvec4(0u, 1u, 2u, 3u))) * (value >> (32u - shift));
    }
    sfeBc7At += bits;
}
void sfeBc7Begin() {
    sfeBc7Words = uvec4(0u);
    sfeBc7At = 0u;
}

// The line the other way round where its first texel's place is in the upper half: the block keeps that place a bit short.
SfeBc7Line sfeBc7Turned(SfeBc7Line line, uint steps) {
    if ((line.places0 & 15u) < steps / 2u) {
        return line;
    }
    SfeBc7Line turned;
    turned.from = line.to;
    turned.to = line.from;
    uint every = steps == 16u ? 0xFFFFFFFFu : 0x33333333u;
    turned.places0 = every - line.places0;
    turned.places1 = every - line.places1;
    turned.error = line.error;
    return turned;
}

void sfeBc7PutPlaces(SfeBc7Line line, uint bits) {
    for (uint i = 0u; i < 16u; ++i) {
        sfeBc7Put(sfeBc7PlaceOf(line.places0, line.places1, i), i == 0u ? bits - 1u : bits);
    }
}

// Mode 5: `three` the colour, `one` the alpha, `turn` the channel the two are read back changed over (0 none, 1 red...).
void sfeBc7Put5(SfeBc7Line three, SfeBc7Line one, uint turn) {
    three = sfeBc7Turned(three, 4u);
    one = sfeBc7Turned(one, 4u);
    sfeBc7Begin();
    sfeBc7Put(32u, 6u);
    sfeBc7Put(turn, 2u);
    sfeBc7Put(uint(three.from.x) >> 1u, 7u);
    sfeBc7Put(uint(three.to.x) >> 1u, 7u);
    sfeBc7Put(uint(three.from.y) >> 1u, 7u);
    sfeBc7Put(uint(three.to.y) >> 1u, 7u);
    sfeBc7Put(uint(three.from.z) >> 1u, 7u);
    sfeBc7Put(uint(three.to.z) >> 1u, 7u);
    sfeBc7Put(uint(one.from.x), 8u);
    sfeBc7Put(uint(one.to.x), 8u);
    sfeBc7PutPlaces(three, 2u);
    sfeBc7PutPlaces(one, 2u);
}

// Mode 6.
void sfeBc7Put6(SfeBc7Line line) {
    line = sfeBc7Turned(line, 16u);
    sfeBc7Begin();
    sfeBc7Put(64u, 7u);
    sfeBc7Put(uint(line.from.x) >> 1u, 7u);
    sfeBc7Put(uint(line.to.x) >> 1u, 7u);
    sfeBc7Put(uint(line.from.y) >> 1u, 7u);
    sfeBc7Put(uint(line.to.y) >> 1u, 7u);
    sfeBc7Put(uint(line.from.z) >> 1u, 7u);
    sfeBc7Put(uint(line.to.z) >> 1u, 7u);
    sfeBc7Put(uint(line.from.w) >> 1u, 7u);
    sfeBc7Put(uint(line.to.w) >> 1u, 7u);
    sfeBc7Put(uint(line.from.x) & 1u, 1u);
    sfeBc7Put(uint(line.to.x) & 1u, 1u);
    sfeBc7PutPlaces(line, 4u);
}

// Off by no more than half a step a channel of a texel: as near as is worth looking for.
const float kSfeBc7Near = 16.0f;

// A line of the channels but the `turn`th's own (sfeBc7Put5: 0 the alpha, 1 red...), the alpha in that one's stead.
vec4 sfeBc7TurnOf(uint turn) {
    return turn == 0u ? vec4(0.0f, 0.0f, 0.0f, 1.0f) : (turn == 1u ? vec4(1.0f, 0.0f, 0.0f, 0.0f)
        : (turn == 2u ? vec4(0.0f, 1.0f, 0.0f, 0.0f) : vec4(0.0f, 0.0f, 1.0f, 0.0f)));
}
vec4 sfeBc7InStead(vec4 v, vec4 own) {
    return vec4(mix(v.xyz, v.www, own.xyz), 0.0f);
}

// The texels into sfeBc7Words, as near as the two modes come.
void sfeBc7Pack() {
    SfeBc7Spread spread = sfeBc7SpreadOf();
    SfeBc7Line whole = sfeBc7Fit(kSfeBc7Whole, spread, vec4(1.0f));
    if (whole.error <= kSfeBc7Near) {
        sfeBc7Put6(whole);
        return;
    }
    // The channel apart from which the others lie nearest a line: what spreads off their line stays, and of what spreads
    // along it and along the channel's own the 4 steps leave a ninth (evenly spread, a step's square over the width's).
    float least = 1e30f;
    uint turn = 0u;
    vec4 squares = vec4(spread.squares[0].x, spread.squares[1].y, spread.squares[2].z, spread.squares[3].w);
    for (uint t = 0u; t < 4u; ++t) {
        vec4 own = sfeBc7TurnOf(t);
        float most;
        sfeBc7Way(spread, vec4(1.0f) - own, most);
        float left = dot(squares, vec4(1.0f) - own) - most + (most + dot(squares, own)) / 9.0f;
        if (left < least) {
            least = left;
            turn = t;
        }
    }
    // Told to be no nearer by far: not fitted.
    if (least > 2.0f * whole.error) {
        sfeBc7Put6(whole);
        return;
    }
    vec4 own = sfeBc7TurnOf(turn);
    SfeBc7Line one = sfeBc7Fit(kSfeBc7One, spread, own);
    SfeBc7Line three = sfeBc7Fit(kSfeBc7Three, spread, vec4(1.0f) - own);
    if (one.error + three.error >= whole.error) {
        sfeBc7Put6(whole);
        return;
    }
    one.from = vec4(dot(one.from, own), 0.0f, 0.0f, 0.0f);
    one.to = vec4(dot(one.to, own), 0.0f, 0.0f, 0.0f);
    three.from = sfeBc7InStead(three.from, own);
    three.to = sfeBc7InStead(three.to, own);
    sfeBc7Put5(three, one, turn);
}

// The texels with an alpha that is no amount but a mark (a number of something, 0..255), kept to the bit: the two marks
// most of them bear, a texel of a third given the nearer one's of the two most borne; a texel of a mark below 0 bears
// none, and takes the most borne. The colour as near as a line of 4 steps comes.
void sfeBc7PackMarked() {
    float first = -1.0f;
    float second = -1.0f;
    uint firstCount = 0u;
    uint secondCount = 0u;
    for (uint i = 0u; i < 16u; ++i) {
        float mark = SFE_BC7_TEXEL(i).w;
        if (mark < 0.0f || mark == first || mark == second) {
            continue;
        }
        uint count = 0u;
        for (uint j = i; j < 16u; ++j) {
            count += SFE_BC7_TEXEL(j).w == mark ? 1u : 0u;
        }
        if (count > firstCount) {
            second = first;
            secondCount = firstCount;
            first = mark;
            firstCount = count;
        }
        else if (count > secondCount) {
            second = mark;
            secondCount = count;
        }
    }
    first = max(first, 0.0f);
    second = second < 0.0f ? first : second;
    SfeBc7Line marks;
    marks.from = vec4(first, 0.0f, 0.0f, 0.0f);
    marks.to = vec4(second, 0.0f, 0.0f, 0.0f);
    marks.places0 = 0u;
    marks.places1 = 0u;
    marks.error = 0.0f;
    for (uint i = 0u; i < 16u; ++i) {
        float mark = SFE_BC7_TEXEL(i).w;
        if (mark >= 0.0f && mark != first && mark == second) {
            if (i < 8u) {
                marks.places0 |= 3u << (4u * i);
            }
            else {
                marks.places1 |= 3u << (4u * (i - 8u));
            }
        }
    }
    sfeBc7Put5(sfeBc7Fit(kSfeBc7Three, sfeBc7SpreadOf(), vec4(1.0f, 1.0f, 1.0f, 0.0f)), marks, 0u);
}
#endif
