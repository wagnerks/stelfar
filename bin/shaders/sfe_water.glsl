#ifndef SFE_WATER_GLSL
#define SFE_WATER_GLSL
// Include after sfe_sky.glsl.

// The wind's waves (WaterWaves.h): its bands, trains and fetch steps.
#define SFE_WAVE_BANDS 10
#define SFE_WAVE_TRAINS 96
#define SFE_WAVE_FETCH_STEPS 10
// The wakes (WaterWaves::kWakes) and the places of each one's track (kWakePoints + 1).
#define SFE_WAKES 4
#define SFE_WAKE_POINTS 49

// The water's look (WaterPass, the Params group "Water look"): its colours by depth, its surf, caustics and glints, and
// what the eye under it sees.
#define SFE_WATER_LOOK     vec4 shallow;        /* rgb the water's colour where it is shallow, w metres down it has turned to its deep colour */     vec4 deep;           /* rgb its colour where it is deep, w the share of the mirror it keeps */     vec4 foamLook;       /* rgb the surf's colour, w how much of it */     vec4 foamLines;      /* x metres out from the edge the surf's lines reach, y metres between them, z each one's width, w the edge's own width */     vec4 lightLook;      /* x the caustics' strength, y metres across one of their cells, z the glints' strength, w metres across a glint's cell */     vec4 underLook;      /* x metres the eye under the water sees, y the sun's shafts' strength, z the specks', w the bubbles' */     vec4 styleLook;      /* x how far the mirrored takes the water's hue, y the drawn swell's strength, z metres across its shapes, w unused */     vec4 underTone;      /* x how far off the sun's path the glints show, y pixels across one, z how much darker down and deep the view under the water is, w the sun seen up through the surface */     vec4 shoreLook;      /* x the caustics' line width of a cell, y metres of white rim at the water's edge, zw unused */

// Mirrors WaterParams in WaterPass.cpp. std140.
#define SFE_WATER_PARAMS \
    SFE_SKY_PARAMS       \
    vec4 surface;        /* xz centre, y level, w half size */ \
    vec4 look;           /* x clarity in metres, yz 1 / render size */ \
    vec4 current;        /* xy the surface current on world x/z, metres a second: what floats drifts with it; z the sky's share left in the sun's shade */ \
    vec4 surf;           /* x the fetch under which the waves raise no surf, y over which all of it, metres (WaterSurface::Vertex) */ \
    vec4 waveBands[SFE_WAVE_BANDS];   /* x wavenumber, y angular frequency, z its first train, w its trains */ \
    vec4 waveTrains[SFE_WAVE_TRAINS]; /* xy wavenumber on x and z, z phase, w share of its band */ \
    vec4 waveHeights[SFE_WAVE_FETCH_STEPS * SFE_WAVE_BANDS / 4]; /* each band's amplitude at each fetch step, [step * bands + band] */ \
    vec4 waveNear;       /* x trains in use, y metres from the eye the surface rises and falls in full to, z to none past, w the shortest wave it rises by */ \
    vec4 wakeHeads[SFE_WAKES];  /* x places of its track, y its length (metres) */ \
    vec4 wakeBoxes[SFE_WAKES];  /* the square it lies in: min x, min z, max x, max z */ \
    vec4 wakePoints[SFE_WAKES * SFE_WAKE_POINTS]; /* each place of its track, the newest first: x, z, when, how fast it went */ \
    vec4 wakeHeights[SFE_WAKES * SFE_WAKE_POINTS / 4]; /* how high its wake starts at each, [wake * points + place] */     SFE_WATER_LOOK

// A cell's point of the caustics' net, wandering round its own small circle.
vec2 sfeCausticPoint(ivec2 cell, float t) {
    uint h = sfeCellHash(cell);
    vec2 base = vec2(float(h & 0xffffu), float(h >> 16u)) / 65535.0;
    float turn = t * (0.6 + 0.5 * base.x) + 6.2831853 * base.y;
    return vec2(cell) + 0.5 + (base - 0.5) * 0.55 + 0.2 * vec2(cos(turn), sin(turn));
}

// How near `p` (in cells) lies to an edge between two cells of a moving Voronoi net: 0 on the edge.
float sfeCausticEdge(vec2 p, float t) {
    ivec2 cell = ivec2(floor(p));
    float first = 8.0;
    float second = 8.0;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            vec2 d = sfeCausticPoint(cell + ivec2(x, y), t) - p;
            float dd = dot(d, d);
            if (dd < first) {
                second = first;
                first = dd;
            }
            else if (dd < second) {
                second = dd;
            }
        }
    }
    return sqrt(second) - sqrt(first);
}

// The bright net the waves focus the sunlight into on what lies under them: thin crisp lines round rounded cells, two nets
// of different sizes drifting against each other, `size` metres across a cell, warped so the cells are not round. 0..~2.
// `footprint` metres a pixel covers: where the lines would be thinner than a pixel they fade into their mean. `lineWidth`
// of a cell: thin crisp lines at 0.07, soft broad ribbons of light towards 0.4.
float sfeCaustics(vec2 p, float t, float size, float footprint, float lineWidth) {
    vec2 at = p / size;
    at += (vec2(sfeValueNoise(at * 0.35 + t * 0.07), sfeValueNoise(at * 0.35 + 7.3 - t * 0.05)) - 0.5) * 1.4
        + (vec2(sfeValueNoise(at * 1.1 + 3.1), sfeValueNoise(at * 1.1 + 9.7)) - 0.5) * 0.25;
    float pixel = footprint / size;
    float width = lineWidth + pixel;
    float a = 1.0 - smoothstep(0.0, width, sfeCausticEdge(at, t * 0.9));
    float b = 1.0 - smoothstep(0.0, width * 1.3, sfeCausticEdge(at * 1.43 + 3.7, t * 1.1));
    // Brighter here and fainter there, as the waves over it focus more or less.
    float swell = 0.55 + 0.9 * sfeValueNoise(at * 0.3 - t * 0.1);
    float net = (a * 0.75 + b * 0.5 + a * b * 0.75) * swell;
    // Far off: their mean, a gentle brightening.
    return mix(net, 0.35, smoothstep(0.08, 0.4, pixel));
}

// How much brighter the waves' focused sunlight makes a point `bottom` under the surface at `level`: the net, strongest
// a little under the surface and gone `fade` metres down, `strength` times it at its brightest. Found where the sun's ray
// through the point crossed the surface.
float sfeCausticLight(vec3 bottom, float level, vec3 toSun, float seconds, float fade, float strength, float size, float footprint, float lineWidth) {
    if (toSun.y <= 0.0 || strength <= 0.0) {
        return 1.0;
    }
    float depth = max(level - bottom.y, 0.0);
    float reach = (1.0 - smoothstep(0.3 * fade, fade, depth)) * smoothstep(0.02, 0.15, depth);
    if (reach <= 0.0) {
        return 1.0;
    }
    vec2 at = bottom.xz + toSun.xz / max(toSun.y, 0.2) * depth;
    return 1.0 + sfeCaustics(at, seconds, size, footprint, lineWidth) * reach * strength * clamp(toSun.y * 3.0, 0.0, 1.0);
}

// A drawn swell, as a painter lays waves on water rather than as they are: soft rounded humps `size` metres across,
// stretched along their crests across `along` (the way the wind blows, unit), drifting with it and slowly stirred so
// their shapes bend. x its height 0..1, yz its slope on world x and z (per metre).
vec3 sfeDrawnSwell(vec2 p, float t, float size, vec2 along) {
    vec2 across = vec2(-along.y, along.x);
    vec3 swell = vec3(0.0);
    const float e = 0.06;
    for (int i = 0; i < 3; ++i) {
        vec2 at = p + (i == 1 ? vec2(e * size, 0.0) : i == 2 ? vec2(0.0, e * size) : vec2(0.0));
        vec2 q = vec2(dot(at, along) * 1.7, dot(at, across) * 0.75) / size;
        q.x -= t * 0.35;
        q += (vec2(sfeValueNoise(q * 0.31 + t * 0.06), sfeValueNoise(q * 0.31 + 5.7 - t * 0.05)) - 0.5) * 2.2;
        float h = sfeValueNoise(q) * 0.7 + sfeValueNoise(q * 2.3 + 3.3 + vec2(t * 0.2, 0.0)) * 0.3;
        if (i == 0) swell.x = h; else if (i == 1) swell.y = (h - swell.x) / (e * size); else swell.z = (h - swell.x) / (e * size);
    }
    return swell;
}

// The water at one place, as the water's fragment shaders draw it: what an application may change of it
// (sfe_user_water.glsl) before they do. Its colours are what it gives back of the light that falls on it, as a ground's
// albedo is.
struct SfeWaterPlace {
    vec3 shallow;    // its colour where it is shallow
    vec3 deep;       // its colour where it is deep
    float depth;     // metres down it has turned to `deep`
    float clarity;   // metres through which what lies under it still shows, as WaterComponent's clarity
    float mirror;    // the share of the reflection kept, 1 all of it
    vec3 foamColour; // the colour of the surf along the shore
};

// The water at a place as the engine has it: the look's colours (SFE_WATER_LOOK's shallow, deep, mirror and surf colour)
// and `clarity` metres clear.
SfeWaterPlace sfeWaterPlace(vec4 shallow, vec4 deep, vec4 foam, float clarity) {
    return SfeWaterPlace(shallow.rgb, deep.rgb, max(shallow.w, 0.05), clarity, deep.w, foam.rgb);
}

// The water's own colour `depth` metres deep at `place`: the shallow one turning to the deep one.
vec3 sfeWaterColour(SfeWaterPlace place, float depth) {
    return mix(place.shallow, place.deep, 1.0 - exp(-max(depth, 0.0) / place.depth));
}

// How much of the light the water at `place` lets through over `metres` of it, each colour by itself: the colours the
// deep one lacks taken first, so what lies deeper goes darker and takes on the deep colour, on the scale the water's own
// colour turns from the shallow one to the deep one (`place.depth`). The deep colour's own is taken too, slower: the
// deep is dark, and what lies in it fades into it rather than only turning its colour.
vec3 sfeWaterThrough(SfeWaterPlace place, float metres) {
    vec3 deepTint = place.deep / max(max(place.deep.r, place.deep.g), max(place.deep.b, 1e-3));
    return exp(-(vec3(1.5) - deepTint) * max(metres, 0.0) / (2.0 * place.depth));
}

// What the water gives back of the light on it: its colour lit by the sun and the sky's light from straight up.
vec3 sfeWaterLit(vec3 colour, vec3 sun, vec3 toSun, vec3 skyLight) {
    return colour * (sun * max(toSun.y, 0.0) + skyLight) / 3.14159265;
}

#endif
