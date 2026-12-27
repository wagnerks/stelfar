#ifndef SFE_BC7_GLSL
#define SFE_BC7_GLSL
// 4 x 4 texels packed as a BC7 block, for a compute shader that makes a compressed picture on the device
// (RenderHardwareInterface::cmdCopyTexture takes the blocks into it). The includer sets sfeBc7Texels, each 0..255 a
// channel, as the format keeps them (an sRGB one's colour in sRGB), row by row, and takes the four words sfeBc7Pack or
// sfeBc7PackMarked leaves in sfeBc7Words.
//
// Of BC7's eight ways to lay a block two are tried, those that hold an alpha: all four channels along one line in 16 steps
// (mode 6: what goes together -- a texel's cover and all that is times it), and three along a line and the fourth along one
// of its own, 4 steps each, whichever of the four it is (mode 5: a channel that goes its own way). The nearer is taken.
vec4 sfeBc7Texels[16];

// What is being fitted: the texels, or some of their channels, the rest 0.
vec4 sfeBc7Work[16];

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

// The work's texels along the line between two ends, each at its nearest place.
SfeBc7Line sfeBc7Place(vec4 from, vec4 to, uint kind) {
    uint steps = kind == kSfeBc7Whole ? 16u : 4u;
    SfeBc7Line line;
    line.from = sfeBc7End(from, kind);
    line.to = sfeBc7End(to, kind);
    line.places0 = 0u;
    line.places1 = 0u;
    line.error = 0.0f;
    for (uint i = 0u; i < 16u; ++i) {
        float nearest = 1e30f;
        uint place = 0u;
        for (uint p = 0u; p < steps; ++p) {
            float w = sfeBc7Weight(p, steps);
            vec4 off = floor((line.from * (64.0f - w) + line.to * w + 32.0f) / 64.0f) - sfeBc7Work[i];
            float d = dot(off, off);
            if (d < nearest) {
                nearest = d;
                place = p;
            }
        }
        line.error += nearest;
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

// The work's best line: along the way its texels spread most, its ends then moved to where the places the texels took put
// them best, twice.
SfeBc7Line sfeBc7Fit(uint kind) {
    vec4 mean = vec4(0.0f);
    for (uint i = 0u; i < 16u; ++i) {
        mean += sfeBc7Work[i];
    }
    mean = mean / 16.0f;
    vec4 cx = vec4(0.0f);
    vec4 cy = vec4(0.0f);
    vec4 cz = vec4(0.0f);
    vec4 cw = vec4(0.0f);
    for (uint i = 0u; i < 16u; ++i) {
        vec4 d = sfeBc7Work[i] - mean;
        cx += d * d.x;
        cy += d * d.y;
        cz += d * d.z;
        cw += d * d.w;
    }
    // From the channel that spreads most: never square to the way looked for.
    vec4 axis = cx;
    float most = cx.x;
    if (cy.y > most) {
        axis = cy;
        most = cy.y;
    }
    if (cz.z > most) {
        axis = cz;
        most = cz.z;
    }
    if (cw.w > most) {
        axis = cw;
        most = cw.w;
    }
    if (most < 1e-4f) {
        return sfeBc7Place(mean, mean, kind);
    }
    for (uint i = 0u; i < 6u; ++i) {
        axis = axis / sqrt(max(dot(axis, axis), 1e-12f));
        axis = vec4(dot(cx, axis), dot(cy, axis), dot(cz, axis), dot(cw, axis));
    }
    axis = axis / sqrt(max(dot(axis, axis), 1e-12f));
    float lo = 1e30f;
    float hi = -1e30f;
    for (uint i = 0u; i < 16u; ++i) {
        float along = dot(sfeBc7Work[i] - mean, axis);
        lo = min(lo, along);
        hi = max(hi, along);
    }
    SfeBc7Line best = sfeBc7Place(mean + axis * lo, mean + axis * hi, kind);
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
            at += sfeBc7Work[i] * a;
            bt += sfeBc7Work[i] * b;
        }
        float det = aa * bb - ab * ab;
        if (det < 1e-4f) {
            break;
        }
        line = sfeBc7Place((at * bb - bt * ab) / det, (bt * aa - at * ab) / det, kind);
        if (line.error < best.error) {
            best = line;
        }
    }
    return best;
}

// The block as it is written, its bits from the lowest on.
uint sfeBc7Words[4];
uint sfeBc7At;
void sfeBc7Put(uint value, uint bits) {
    uint word = sfeBc7At >> 5u;
    uint shift = sfeBc7At & 31u;
    sfeBc7Words[word] |= value << shift;
    if (shift + bits > 32u) {
        sfeBc7Words[word + 1u] |= value >> (32u - shift);
    }
    sfeBc7At += bits;
}
void sfeBc7Begin() {
    sfeBc7Words[0] = 0u;
    sfeBc7Words[1] = 0u;
    sfeBc7Words[2] = 0u;
    sfeBc7Words[3] = 0u;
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

// The texels into sfeBc7Words, as near as the two modes come.
void sfeBc7Pack() {
    for (uint i = 0u; i < 16u; ++i) {
        sfeBc7Work[i] = sfeBc7Texels[i];
    }
    SfeBc7Line whole = sfeBc7Fit(kSfeBc7Whole);
    float best = whole.error;
    uint turn = 4u;
    SfeBc7Line three = whole;
    SfeBc7Line one = whole;
    for (uint t = 0u; t < 4u && best > 0.0f; ++t) {
        for (uint i = 0u; i < 16u; ++i) {
            vec4 v = sfeBc7Texels[i];
            float own = t == 0u ? v.w : (t == 1u ? v.x : (t == 2u ? v.y : v.z));
            sfeBc7Work[i] = vec4(own, 0.0f, 0.0f, 0.0f);
        }
        SfeBc7Line o = sfeBc7Fit(kSfeBc7One);
        if (o.error >= best) {
            continue;
        }
        for (uint i = 0u; i < 16u; ++i) {
            vec4 v = sfeBc7Texels[i];
            sfeBc7Work[i] = vec4(t == 1u ? v.w : v.x, t == 2u ? v.w : v.y, t == 3u ? v.w : v.z, 0.0f);
        }
        SfeBc7Line c = sfeBc7Fit(kSfeBc7Three);
        if (c.error + o.error < best) {
            best = c.error + o.error;
            turn = t;
            three = c;
            one = o;
        }
    }
    if (turn < 4u) {
        sfeBc7Put5(three, one, turn);
    }
    else {
        sfeBc7Put6(whole);
    }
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
        float mark = sfeBc7Texels[i].w;
        if (mark < 0.0f || mark == first || mark == second) {
            continue;
        }
        uint count = 0u;
        for (uint j = i; j < 16u; ++j) {
            count += sfeBc7Texels[j].w == mark ? 1u : 0u;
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
        vec4 v = sfeBc7Texels[i];
        sfeBc7Work[i] = vec4(v.x, v.y, v.z, 0.0f);
        if (v.w >= 0.0f && v.w != first && v.w == second) {
            if (i < 8u) {
                marks.places0 |= 3u << (4u * i);
            }
            else {
                marks.places1 |= 3u << (4u * (i - 8u));
            }
        }
    }
    sfeBc7Put5(sfeBc7Fit(kSfeBc7Three), marks, 0u);
}
#endif
