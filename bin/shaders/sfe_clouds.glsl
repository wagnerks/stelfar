#ifndef SFE_CLOUDS_GLSL
#define SFE_CLOUDS_GLSL

// The sky's clouds as a body of cloud in a shell round the earth, from `base` to `base + thickness` metres up, a ray
// marched through it: what the eye sees of them comes from where they are and how the sun reaches them, so they are
// whole from any side and at any distance, seen from under as from afar, and the weather's cover makes heaps of them,
// a deck or a storm's towers out of one field. Their shapes from noise (NoiseTextures, made in code): a map of where over
// the land they are and of what kind, a volume of heaps and one of the billows that wear a heap's edge away. Their
// colour is the painted sky's (sfeCloudTones): a lit white, a shade in the sky's own blue, in bands, a ray's light
// being worked out as a real cloud's is and then laid on that palette. Numbers: SkyParams::clouds (Params "Clouds").
// Needs sfe_sky.glsl first.

const float kSfeEarthRadius = 6360e3;
// Reads that find a cloud's edge between two that straddle it (sfeCloudEdge).
const int kSfeEdgeReads = 3;

// The layer the clouds are in this frame.
struct SfeCloudLayer {
    vec3 eye;
    float base;   // metres up their bases are
    float height; // metres from a base up to the top of the tallest
    float cover;  // the weather's cloud cover
    float storm;  // how stormy
    float deck;   // how far they have run together into one deck (sfeSkyColours)
    vec2 drift;   // metres the wind has carried them
    vec2 way;     // the way the wind blows, along which they are drawn out
};

SfeCloudLayer sfeCloudLayer(vec3 eye, float cover, float storm, float deck, vec2 drift, vec4 c[10]) {
    SfeCloudLayer l;
    l.eye = eye;
    l.base = c[0].x;
    // Thicker as they run together into a deck, thicker still in a storm.
    l.height = c[0].y + deck * c[9].y + storm * c[0].z;
    l.cover = cover;
    l.storm = storm;
    l.deck = deck;
    l.drift = drift * c[5].w;
    l.way = normalize(-drift + vec2(1e-3, 0.0));
    return l;
}

// Where `xz` is in the clouds' own pattern: carried by the wind and drawn out along it.
vec2 sfeCloudPlace(vec2 xz, SfeCloudLayer l, float stretch) {
    vec2 at = xz + l.drift;
    return vec2(dot(at, l.way) / stretch, dot(at, vec2(-l.way.y, l.way.x)));
}

float sfeRemap01(float x, float from, float to) {
    return clamp((x - from) / max(to - from, 1e-4), 0.0, 1.0);
}

// Metres up a point `along` metres from the eye along a ray of height `mu` (its sine) is, over the round earth: stable
// in floats, where the sphere's radius left as it is would lose the metres.
float sfeHeightAlong(float eyeHeight, float mu, float along) {
    float flat2 = along * along * (1.0 - mu * mu);
    float up = eyeHeight + along * mu;
    return up + flat2 / (sqrt(flat2 + (kSfeEarthRadius + up) * (kSfeEarthRadius + up)) + kSfeEarthRadius + up);
}

// Metres along a ray of height `mu` from `h` metres up to where it leaves a sphere `r` metres up round the earth, from
// inside it (h < r), in a form that keeps its precision.
float sfeShellExit(float h, float mu, float r) {
    float b = (kSfeEarthRadius + h) * mu;
    float c = (r - h) * (2.0 * kSfeEarthRadius + r + h);
    float s = sqrt(b * b + c);
    return b > 0.0 ? c / (b + s) : s - b;
}

// Metres along a ray of height `mu` from `h` metres up to where it meets a sphere `r` metres up from outside it
// (h > r), or -1 where it passes over.
float sfeShellEnter(float h, float mu, float r) {
    float b = (kSfeEarthRadius + h) * mu;
    float c = (h - r) * (2.0 * kSfeEarthRadius + r + h);
    float disc = b * b - c;
    if (b >= 0.0 || disc < 0.0) {
        return -1.0;
    }
    return c / (-b + sqrt(disc));
}

// Where a ray from the eye along `dir` is in the layer: from x to y metres along it, none where y <= x. No further
// than `reach`; a ray down into the ground none.
vec2 sfeCloudSpan(SfeCloudLayer l, vec3 dir, float reach) {
    float h = l.eye.y;
    float mu = dir.y;
    float top = l.base + l.height;
    vec2 span;
    if (h < l.base) {
        if (sfeShellEnter(h, mu, 0.0) > 0.0) {
            return vec2(0.0, -1.0);
        }
        span = vec2(sfeShellExit(h, mu, l.base), sfeShellExit(h, mu, top));
    } else if (h < top) {
        float down = sfeShellEnter(h, mu, l.base);
        span = vec2(0.0, down > 0.0 ? down : sfeShellExit(h, mu, top));
    } else {
        float into = sfeShellEnter(h, mu, top);
        if (into < 0.0) {
            return vec2(0.0, -1.0);
        }
        float down = sfeShellEnter(h, mu, l.base);
        span = vec2(into, down > 0.0 ? down : into + 2.0 * l.height / max(-mu, 0.05));
    }
    span.y = min(span.y, reach);
    return span;
}

// How much of the column of the layer over `xz` is cloud (x), of what kind (y: 0 a flat low sheet, 1 a tall heap) and
// how tall it grows there against the tallest of its kind (z): clouds side by side not all of one height, a deck
// thicker and darker in places.
vec3 sfeCloudColumn(sampler2D weather, vec2 xz, SfeCloudLayer l, vec4 c[10]) {
    vec2 place = sfeCloudPlace(xz, l, c[8].z);
    vec4 w = textureLod(weather, place / c[0].w, 0.0);
    float pattern = mix(w.r, w.b, 0.3);
    // The map's columns past a threshold that falls as the weather's cover grows; in fair weather none of them whole,
    // so the heaps' own shapes part them; running together into a deck, every one whole.
    float cover = clamp((pattern - (1.0 - pow(l.cover, c[7].y) * c[2].x)) * c[2].y, 0.0, 1.0);
    cover = mix(cover * c[6].w, c[7].x, l.deck);
    float kind = clamp(w.g + c[6].y, 0.0, 1.0);
    // Running together into a deck they flatten into a sheet; in a storm they tower.
    kind = mix(kind, c[2].z, l.deck * (1.0 - l.storm));
    // A storm's towers stand where the map is thickest, over a deck between them.
    kind = mix(kind, 1.0, l.storm * smoothstep(0.35, 0.75, pattern));
    vec4 v = textureLod(weather, place / (c[0].w * c[8].y), 0.0);
    return vec3(cover, kind, mix(c[8].x, 1.0, v.b));
}

// How thick the cloud is at `p`, `height` metres up, in a column `column` (sfeCloudColumn): 0 none, 1 its thickest;
// `up` how far up its own height it is there (0 its base, 1 its top). `fine` with the billows that wear its edge.
// Signed: past 0 inside the cloud, 1 where it is whole; below 0 outside it, by how far in the same measure -- so between
// two points, one in it and one out, where its edge lies is where this goes through 0. `apart`: metres between the
// reads it is one of, the billows finer than a few times that left out (gone to what they are on the whole), as a
// texture's finer levels are: read further apart than they are fine, they showed through as a comb of fine stripes
// along a cloud's edge, each row of pixels reading them at other places.
float sfeCloudSigned(sampler3D shape, sampler3D detail, vec3 p, float height, vec3 column, bool fine, float apart, SfeCloudLayer l, vec4 c[10], out float up) {
    float tall = l.height * mix(0.3, 1.0, column.y) * column.z;
    up = (height - l.base) / max(tall, 1.0);
    if (up <= 0.0 || up >= 1.0 || column.x <= 0.0) {
        return -1.0;
    }
    // A flat base and a round top: the tall kinds full most of the way up, the flat ones only low down.
    float profile = smoothstep(0.0, 0.15, up) * (1.0 - smoothstep(mix(0.2, 0.65, column.y), 1.0, up));
    vec3 at = vec3(sfeCloudPlace(p.xz, l, sqrt(c[8].z)), height) / c[1].x;
    vec4 n = textureLod(shape, at, 0.0);
    // Perlin-Worley dilated by the Worley lumps: heaps piled of round lumps.
    float lumps = n.g * 0.625 + n.b * 0.25 + n.a * 0.125;
    float heap = sfeRemap01(n.r, lumps - 1.0, 1.0);
    // Cut by the column's cover: how far its heap stands past what the cover leaves out.
    float d = min(heap * profile - (1.0 - column.x), column.x);
    if (fine && d > -0.05) {
        vec3 e = textureLod(detail, vec3(sfeCloudPlace(p.xz + l.drift * 0.4, l, 1.0), height) / c[1].y, 0.0).rgb;
        // Its three sizes: a half, a quarter and an eighth of its tile.
        vec3 sizes = c[1].y * vec3(0.5, 0.25, 0.125);
        vec3 kept = smoothstep(2.0 * apart, 4.0 * apart, sizes);
        float wear = dot(mix(vec3(0.5), e, kept), vec3(0.625, 0.25, 0.125));
        // Wisps under a heap, billows over it.
        wear = mix(1.0 - wear, wear, clamp(up * 6.0, 0.0, 1.0)) * c[1].z;
        d = (d - wear) / max(1.0 - wear, 1e-3);
    }
    // Solid a little way in from its edge, as a painted one is, not thinning out over its whole breadth: crisp over, soft
    // under, where a painted one melts into the sky.
    return d / max(c[6].z * mix(c[8].w, 1.0, smoothstep(0.0, 0.45, up)), 1e-4);
}

// How thick the cloud is at `p`: sfeCloudSigned, 0 outside it.
float sfeCloudAt(sampler3D shape, sampler3D detail, vec3 p, float height, vec3 column, bool fine, float apart, SfeCloudLayer l, vec4 c[10], out float up) {
    return clamp(sfeCloudSigned(shape, detail, p, height, column, fine, apart, l, c, up), 0.0, 1.0);
}

// Henyey-Greenstein, 1 for light scattered evenly.
float sfeCloudPhase(float cosine, float g) {
    float g2 = g * g;
    return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cosine, 1e-4), 1.5);
}

// The light at a sample in the painted tones: the sun's through what stands between them, the sky's through the cloud
// over it (`sky`, 1 none over it), in bands.
vec3 sfeCloudPaint(float sun, float sky, float cosine, float deck, SfeCloudTones t, vec4 c[10]) {
    float light = sun * c[4].z * mix(1.0, sfeCloudPhase(cosine, 0.3), 0.4) + mix(c[4].y, c[4].x, sky);
    float tone = clamp(light, 0.0, 1.0);
    float bands = smoothstep(c[3].x - 0.04, c[3].x + 0.04, tone) * 0.55 + smoothstep(c[3].y - 0.04, c[3].y + 0.04, tone) * 0.45;
    // What the sun reaches takes its colour: warm at sunset.
    float sunGrey = dot(t.lightColour, vec3(0.2126, 0.7152, 0.0722));
    vec3 warm = sunGrey > 1e-4 ? t.lightColour / sunGrey : vec3(1.0);
    vec3 lit = t.lit * mix(vec3(1.0), warm, c[7].w * clamp(sun, 0.0, 1.0));
    // Its shade the sky's own blue, as bright against the lit side as a painter keeps it: mixed from the white and a dark
    // blue it only went grey.
    float litGrey = dot(lit, vec3(0.2126, 0.7152, 0.0722));
    float shadeGrey = dot(t.shade, vec3(0.2126, 0.7152, 0.0722));
    // Under a deck, where no sun lights them, their shade as dark as the deck's is.
    vec3 shade = mix(t.shade / max(shadeGrey, 1e-5) * litGrey * c[9].x, t.shade, deck);
    // In bands where the sun lights them; smooth under a deck, where no sun draws an edge between light and shade.
    vec3 colour = mix(shade, lit, mix(bands, tone, mix(c[3].z, 1.0, deck)));
    // Its thin edge towards the sun glows.
    return colour + t.lightColour * sun * pow(max(cosine, 0.0), 8.0) * c[3].w * 0.15;
}

// Metres along a ray of height `mu` from `h` metres up to where it crosses the sphere `r` metres up round the earth on its
// way: out of it from inside, into it from outside; -1 where it does not (going down, it passes over).
float sfeShellCross(float h, float mu, float r) {
    return h < r ? sfeShellExit(h, mu, r) : sfeShellEnter(h, mu, r);
}

// The light a sample of cloud at `p` gives the eye, in the painted tones: `height` metres up, in `column` (sfeCloudColumn
// over p.xz), `up` how far up its own height, `along` metres from the eye. `full` the light worked out towards the sun;
// without, from how high up it is.
vec3 sfeCloudLight(sampler3D shape, sampler3D detail, sampler2D weather, vec3 p, float height, vec3 column, float up, float along,
                   bool full, float cosine, SfeCloudLayer l, SfeCloudTones t, vec3 skyColour, vec4 c[10]) {
    // Towards the light: a few samples further and further apart, the nearer two with the billows.
    const float kLightAt[6] = float[](0.02, 0.06, 0.13, 0.25, 0.45, 0.8);
    const float kLightSpan[6] = float[](0.04, 0.05, 0.09, 0.15, 0.25, 0.42);
    // And up, for the sky's light: three samples over the layer's height.
    const float kOverAt[3] = float[](0.06, 0.25, 0.6);
    const float kOverSpan[3] = float[](0.12, 0.28, 0.6);
    float sun;
    float sky;
    if (full) {
        // As far as the same share of the layer: a storm's towers are looked through further.
        float reach = c[5].y * l.height / max(c[0].y, 1.0);
        float depth = 0.0;
        for (int j = 0; j < 6; ++j) {
            float rr = kLightAt[j] * reach;
            vec3 q = p + t.toLight * rr;
            float qUp;
            depth += sfeCloudAt(shape, detail, q, height + t.toLight.y * rr, sfeCloudColumn(weather, q.xz, l, c), j < 2, kLightSpan[j] * reach, l, c, qUp) * kLightSpan[j] * reach;
        }
        float od = depth / reach * c[7].z;
        // Beer's law, with the light scattered more than once in the cloud kept a while longer.
        sun = max(exp(-od), exp(-od * 0.25) * 0.7);
        // And the sky's from over it, through the cloud there: a heap's top in it, its base under all of it, a deck
        // lighter where it is thin and darker where it is thick. Straight up, in the sample's own column: the map not
        // read again for it.
        float over = 0.0;
        for (int j = 0; j < 3; ++j) {
            float rr = kOverAt[j] * l.height;
            vec3 q = p + vec3(0.0, rr, 0.0);
            float qUp;
            over += sfeCloudAt(shape, detail, q, height + rr, column, false, kOverSpan[j] * l.height, l, c, qUp) * kOverSpan[j] * l.height;
        }
        sky = exp(-over / l.height * c[9].z);
    }
    else {
        sun = up * up;
        sky = up;
    }
    vec3 col = sfeCloudPaint(sun, sky, cosine, l.deck, t, c);
    // A storm's bases dark.
    col *= 1.0 - c[6].x * l.storm * (1.0 - up);
    // A far one fades into the sky behind it.
    return mix(col, skyColour, 1.0 - exp(-along / c[4].w));
}

// The field (sfeCloudSigned) `along` metres along the ray from the eye.
float sfeCloudSignedAlong(sampler3D shape, sampler3D detail, sampler2D weather, vec3 dir, float along, bool full, float apart,
                          SfeCloudLayer l, vec4 c[10], out float up) {
    vec3 p = l.eye + dir * along;
    return sfeCloudSigned(shape, detail, p, sfeHeightAlong(l.eye.y, dir.y, along), sfeCloudColumn(weather, p.xz, l, c), full, apart, l, c, up);
}

// Where a cloud's edge is along the ray between a read in it (`tIn`, `eIn`) and one out of it: narrowed down on the
// field itself, each read where it would go through 0 on the line between the ends found so far (a little towards their
// middle, so the far end moves too), the end in the cloud and the end out of it kept. `inside` how much cloud there is
// from the read in it to the edge: its thickness over the way, through the reads found in it.
float sfeCloudEdge(sampler3D shape, sampler3D detail, sampler2D weather, vec3 dir, float tIn, float eIn, float tOut, float eOut,
                   bool full, float apart, SfeCloudLayer l, vec4 c[10], out float inside) {
    inside = 0.0;
    for (int b = 0; b < kSfeEdgeReads; ++b) {
        float tm = mix(tOut + (tIn - tOut) * (-eOut) / (eIn - eOut), 0.5 * (tIn + tOut), 0.25);
        float upm;
        float em = sfeCloudSignedAlong(shape, detail, weather, dir, tm, full, apart, l, c, upm);
        if (em > 0.0) {
            inside += 0.5 * (min(eIn, 1.0) + min(em, 1.0)) * abs(tm - tIn);
            tIn = tm;
            eIn = em;
        }
        else {
            tOut = tm;
            eOut = em;
        }
    }
    float edge = tOut + (tIn - tOut) * (-eOut) / (eIn - eOut);
    inside += 0.5 * min(eIn, 1.0) * abs(edge - tIn);
    return edge;
}

// What a ray has seen of the clouds so far, read after read: how much of what is behind still shows, the clouds'
// colour as much as they hide it (premultiplied), and the last read -- metres along the ray, how far in or out of the
// cloud (sfeCloudSigned) and its colour.
struct SfeCloudSum {
    float through;
    vec3 colour;
    float along;
    float e;
    vec3 col;
};

// One more read into `s`: from its last to this one, the cloud going from its thickness to this one's; one in it and one
// out, in it only as far as its edge between them, found on the cloud's own field (sfeCloudEdge), as a ray-caster
// starts on a volume's boundary, so a cloud's edge lies where it is, not on a sheet.
void sfeCloudAdd(inout SfeCloudSum s, float along, float e, vec3 col, sampler3D shape, sampler3D detail, sampler2D weather,
                 vec3 dir, bool full, float apart, SfeCloudLayer l, vec4 c[10]) {
    float gap = min(along - s.along, c[2].w);
    if (gap > 0.0 && s.through >= 0.01 && (e > 0.0 || s.e > 0.0)) {
        float d = clamp(e, 0.0, 1.0);
        float lastD = clamp(s.e, 0.0, 1.0);
        float a;
        vec3 seen;
        if (e > 0.0 && s.e > 0.0) {
            a = 1.0 - exp(-0.5 * (d + lastD) * c[1].w * gap);
            seen = (col * d + s.col * lastD) / (d + lastD);
        }
        else {
            float inside;
            sfeCloudEdge(shape, detail, weather, dir, e > 0.0 ? along : s.along, max(e, s.e), e > 0.0 ? s.along : along, min(e, s.e),
                         full, apart, l, c, inside);
            a = 1.0 - exp(-inside * c[1].w);
            seen = e > 0.0 ? col : s.col;
        }
        s.colour += s.through * a * seen;
        s.through *= 1.0 - a;
    }
    s.along = along;
    s.e = e;
    s.col = col;
}

// And from its last read to `end`, metres along the ray where it leaves the clouds, the cloud thinning to none.
void sfeCloudEnd(inout SfeCloudSum s, float end, vec4 c[10]) {
    float d = clamp(s.e, 0.0, 1.0);
    if (s.through >= 0.01 && d > 0.0) {
        float a = 1.0 - exp(-0.5 * d * c[1].w * clamp(end - s.along, 0.0, c[2].w));
        s.colour += s.through * a * s.col;
        s.through *= 1.0 - a;
    }
}

// What a march saw (rgb its colour, a the share that gets through): rgb as much as it hides (premultiplied), a how much;
// all but hidden, all of it.
vec4 sfeCloudSeen(vec4 sum) {
    float hides = 1.0 - sum.a;
    if (sum.a < 0.01) {
        return vec4(sum.rgb / hides, 1.0);
    }
    return vec4(sum.rgb, hides);
}

// What two runs of a march saw (rgb their colour, a the share that gets through), the nearer over the farther: the run
// they make together.
vec4 sfeCloudOver(vec4 near, vec4 far) {
    return vec4(near.rgb + near.a * far.rgb, near.a * far.a);
}

// A run of a march's reads (sfeCloudMarchRun): what it saw on the finer sheets and on the coarser (rgb its colour, a the
// share that gets through), and how far the ray is from the coarser to the finer.
struct SfeCloudRun {
    vec4 fine;
    vec4 coarse;
    float toFine;
};

// What a whole march saw, its runs laid over each other near to far (sfeCloudOver): rgb as much as it hides
// (premultiplied), a how much.
vec4 sfeCloudRunSeen(SfeCloudRun run) {
    vec4 fine = sfeCloudSeen(run.fine);
    return run.toFine < 1.0 ? mix(sfeCloudSeen(run.coarse), fine, run.toFine) : fine;
}

// How many of a march's reads lie on the ray: the first that does not (a sheet met past `end`, or one never met) ends
// the march, and the sheets are met one after another, so those before it all do.
int sfeCloudReads(float h, float mu, float base, float sub, int first, int count, bool rising, float end) {
    int lo = 0;
    int hi = count;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        int m = rising ? first + mid : first - mid;
        float along = sfeShellCross(h, mu, base + sub * float(m));
        if (along < 0.0 || along > end) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }
    return lo;
}

// Where the `part`-th of `parts` runs of a march's `reads` starts: an even share, one on where the read before it would
// be on a finer sheet only, so that the coarser sum (every other sheet, `first` + n even) takes up from it as well.
int sfeCloudRunStart(int part, int parts, int reads, int first) {
    if (part <= 0) {
        return 0;
    }
    if (part >= parts) {
        return reads;
    }
    int start = part * reads / parts;
    if (((first + start - 1) & 1) != 0) {
        start += 1;
    }
    return min(start, reads);
}

// The clouds along `dir`: rgb their colour as much as they hide what is behind (premultiplied), a how much they hide.
// Read on level sheets through the layer, from its base to the top of its tallest (`base`, `height`), where the ray
// crosses each, in the order it does: up through those over the eye, or down through those under it. Each sheet fixed
// where it is in the world, so the picture stands still however the eye moves or turns, and the clouds are seen in
// tiers, sheet over sheet, as painted skies have them. Read along the ray instead, a step begun somewhere new each
// frame, they shook as the eye moved and were grainy wherever the picture's smoothing over frames gathered too little.
//
// `layers` sheets at the least; a ray seen low crosses each one's slab a long way and is read on finer sheets between
// them, 2, 4, 8... of them a slab, as many as `slab long` metres apart along it need, or what one of the picture's
// texels the clouds are marched for (`pixel`, radians across) covers where the ray meets the layer, whichever is more:
// closer than a texel covers, the reads only cost (a ray seen low over the horizon meets the layer tens of kilometres
// off, where a texel covers tens of metres: read every 15 m, the sky seen 15 degrees up cost 11 ms at 1440p, 7.8 read
// a texel apart). `finest` at most: the sky's `slab reads`; a reflection's 1, none: its ripples break the clouds up anyway, and read with the sky's,
// water seen low over it cost more than the sky itself. And as a texture's levels are, between two of them by how far
// it is from one to the next: the finer ones are the coarser ones
// and those halfway between, so a ray's reads stand where its neighbour's do and none moves from one row of pixels to
// the next. Read on as many of them as each ray alone needed, the reads all moved wherever one more fitted, a comb of
// fine lines along the clouds' edges, row after row. `full` the light worked out towards the sun and the billows read;
// without, the light from how high up a heap a sample is (the water's reflection: sfeCloudsSeen).
//
// The march's reads in `parts` runs one after another along the ray, this the `part`-th of them: each starts from the
// read before it (taken, not added), as the whole march would, so the runs laid over each other near to far
// (sfeCloudOver) are the whole march, but for what a run reads behind clouds the runs before it already hide: a march
// shared by several lanes, each with a shorter way to go. One run of one is the whole march (sfeCloudMarch).
SfeCloudRun sfeCloudMarchRun(sampler3D shape, sampler3D detail, sampler2D weather, vec3 dir, int layers, float finest, float pixel,
                             bool full, SfeCloudLayer l, SfeCloudTones t, vec3 skyColour, vec4 c[10], int part, int parts) {
    SfeCloudRun run = SfeCloudRun(vec4(0.0, 0.0, 0.0, 1.0), vec4(0.0, 0.0, 0.0, 1.0), 1.0);
    vec2 span = sfeCloudSpan(l, dir, c[2].w);
    if (span.y <= span.x) {
        return run;
    }
    float h = l.eye.y;
    float mu = dir.y;
    float spacing = l.height / float(layers);
    bool rising = h < l.base || mu >= 0.0;
    // How steep the ray is where it meets the layer (or in it, where the eye is), and how long a way it goes through
    // a slab there: how many finer sheets it needs, and how far apart that reads it. As smooth from pixel to pixel as
    // the ray's own height.
    float meet = clamp(h, l.base, l.base + l.height);
    float level = (kSfeEarthRadius + h) / (kSfeEarthRadius + meet);
    float sine = sqrt(max(1.0 - level * level * (1.0 - mu * mu), 0.0));
    float slab = spacing / max(sine, 1e-4);
    int most = max(int(log2(max(finest, 1.0)) + 1e-3), 0);
    float reads = max(c[5].z, pixel * span.x);
    float fit = clamp(log2(max(slab / max(reads, 1.0), 1.0)), 0.0, float(most));
    int coarse = min(int(fit), most);
    // How far the ray is from the coarser to the finer; right on one of them, that one alone.
    float toFine = fit - float(coarse);
    int fine = toFine > 0.0 ? coarse + 1 : coarse;
    toFine = toFine > 0.0 ? toFine : 1.0;
    float apart = slab / exp2(fit);
    int perSlab = 1 << fine;
    int total = layers * perSlab;
    float sub = spacing / float(perSlab);
    // The finer sheet the eye is at, counted from the base: the coarser ones every other.
    float at = (h - l.base) / sub;
    int first = rising ? clamp(int(ceil(at)), 0, total + 1) : clamp(int(floor(at)), -1, total);
    int count = rising ? total + 1 - first : first + 1;
    float cosine = dot(dir, t.toLight);
    // This run's reads: the whole march's shared out by how many lie on the ray.
    int onRay = parts > 1 ? sfeCloudReads(h, mu, l.base, sub, first, count, rising, span.y) : count;
    int from = sfeCloudRunStart(part, parts, onRay, first);
    int to = sfeCloudRunStart(part + 1, parts, onRay, first);
    SfeCloudSum fineSum = SfeCloudSum(1.0, vec3(0.0), span.x, -1.0, vec3(0.0));
    SfeCloudSum coarseSum = fineSum;
    for (int n = from > 0 ? from - 1 : 0; n < to; ++n) {
        int m = rising ? first + n : first - n;
        float height = l.base + sub * float(m);
        float along = sfeShellCross(h, mu, height);
        if (along < 0.0 || along > span.y) {
            break;
        }
        vec3 p = l.eye + dir * along;
        vec3 column = sfeCloudColumn(weather, p.xz, l, c);
        float up = 0.0;
        float e = column.x > 0.0 ? sfeCloudSigned(shape, detail, p, height, column, full, apart, l, c, up) : -1.0;
        vec3 col = e > 0.0 ? sfeCloudLight(shape, detail, weather, p, height, column, up, along, full, cosine, l, t, skyColour, c) : vec3(0.0);
        if (n < from) {
            // The read before the run: where both sums take up from (on a coarser sheet: sfeCloudRunStart).
            fineSum = SfeCloudSum(1.0, vec3(0.0), along, e, col);
            coarseSum = fineSum;
            continue;
        }
        sfeCloudAdd(fineSum, along, e, col, shape, detail, weather, dir, full, apart, l, c);
        if (toFine < 1.0 && (m & 1) == 0) {
            sfeCloudAdd(coarseSum, along, e, col, shape, detail, weather, dir, full, apart, l, c);
        }
        if (fineSum.through < 0.01 && (toFine >= 1.0 || coarseSum.through < 0.01)) {
            break;
        }
    }
    if (part == parts - 1) {
        sfeCloudEnd(fineSum, span.y, c);
        sfeCloudEnd(coarseSum, span.y, c);
    }
    run.fine = vec4(fineSum.colour, fineSum.through);
    run.coarse = vec4(coarseSum.colour, coarseSum.through);
    run.toFine = toFine;
    return run;
}

// The clouds along `dir`, the whole march (sfeCloudMarchRun): rgb their colour as much as they hide (premultiplied), a
// how much they hide.
vec4 sfeCloudMarch(sampler3D shape, sampler3D detail, sampler2D weather, vec3 dir, int layers, float finest, float pixel, bool full,
                   SfeCloudLayer l, SfeCloudTones t, vec3 skyColour, vec4 c[10]) {
    return sfeCloudRunSeen(sfeCloudMarchRun(shape, detail, weather, dir, layers, finest, pixel, full, l, t, skyColour, c, 0, 1));
}

// The clouds as a reflection sees them: coarse, a few sheets and none finer between them, the light from how high up a
// heap a sample is.
vec4 sfeCloudsSeen(sampler3D shape, sampler2D weather, sampler2D skyLut, vec3 eye, vec3 dir, vec3 toSun, vec3 sunColor,
                   float brightness, float coverage, float storm, vec2 drift, vec4 paint[13], vec4 c[10]) {
    if (dir.y < -0.01) {
        return vec4(0.0);
    }
    SfeSkyColours colours = sfeSkyColours(skyLut, dir, toSun, brightness, coverage, paint);
    SfeCloudTones tones = sfeCloudTones(colours, toSun, sunColor, brightness, paint);
    SfeCloudLayer layer = sfeCloudLayer(eye, coverage, storm, colours.deck, drift, c);
    vec3 skyColour = mix(colours.horizon, colours.zenith, pow(smoothstep(-0.02, paint[5].w, dir.y), 0.8));
    return sfeCloudMarch(shape, shape, weather, dir, 12, 1.0, 0.0, false, layer, tones, skyColour, c);
}

#endif
