#ifndef SFE_SKY_COVER_GLSL
#define SFE_SKY_COVER_GLSL
// How much of the sky's light reaches a point past what stands over it: a wood's crowns over its floor and its trunks, a
// crown's outer leaves over its inner ones. Read off a map of the tops of what casts a shadow, seen from straight above
// (SkyCoverPass): the sky is looked for along rays out of the point, each blocked where the map has a top above it.
// One text for the lighting (deferred_shading.fs) and for C++ (renderModule/SkyCoverRule.h, whose tests hold it to what
// a sky does), so it is written in what GLSL and C++ share -- scalars, uint, f-suffixed literals, arrays of them filled
// by braces, no vectors, no includes -- and every function is SFE_SKY_COVER_FN. An includer that walks the rays defines
// SFE_SKY_COVER_OPEN(x, y, z): the share, 0..1, of the map round (x, z) whose top is no higher than y; one that only
// weighs rays walked elsewhere (the lighting) needs none.
#ifndef SFE_SKY_COVER_FN
#define SFE_SKY_COVER_FN
#endif

// The rays: three rings round the zenith of six each, at the angles from it whose tangents these are. Each ring stands
// for a third of the light an even sky lays on a level surface (sin^2 of its angle at 1/6, 1/2 and 5/6, the middles of
// three equal shares of it), so on such a surface every ray weighs the same.
SFE_SKY_COVER_FN float sfeSkyCoverRingTan(uint ring) {
    return ring == 0u ? 0.4472136f : (ring == 1u ? 1.0f : 2.2360680f);
}

// The heights over the point at which a ray asks the map, in lifts: the first at the lift itself, below which nothing
// counts (grass, a body, a car's roof, a tent's under its own ShelterComponent), then every 1.4 of it to ten lifts and
// more, over a pine's crown at the lift of 3 m. Evenly, not further apart the higher: a ray passes over a wood between
// two of them only where a wood's top is less than 1.4 lifts over the height at which the ray reaches it.
SFE_SKY_COVER_FN float sfeSkyCoverRise(uint tap) {
    return 1.0f + 1.4f * float(tap);
}

// The rays, numbered ring by ring from the zenith's, six to a ring.
#define SFE_SKY_COVER_RAYS 18u

// Ray `ray`'s angle round the zenith: 60 degrees between a ring's rays, each ring turned a third of that from the one inside it.
SFE_SKY_COVER_FN float sfeSkyCoverAzimuth(uint ray) {
    uint ring = ray / 6u;
    return (float(ray - ring * 6u) + float(ring) / 3.0f) * 1.0471976f;
}

// How far ray `ray` runs along x and along z for each metre it rises: its ring's tangent times the cosine and the sine of
// its azimuth, written out (SkyCoverTests holds them to the two), as the lighting weighs all the rays at every pixel and
// worked those sines out there each time.
const float kSfeSkyCoverRunX[18] = {
    0.4472136f, 0.223606781f, -0.223606838f, -0.4472136f, -0.223606724f, 0.223606895f,
    0.939692615f, 0.173648114f, -0.766044516f, -0.939692565f, -0.173647969f, 0.76604461f,
    1.712927419f, -0.388289312f, -2.101216699f, -1.712927209f, 0.388289635f, 2.101216811f
};
const float kSfeSkyCoverRunZ[18] = {
    0.0f, 0.387298349f, 0.387298317f, -0.000000065f, -0.387298382f, -0.387298284f,
    0.342020159f, 0.984807764f, 0.642787522f, -0.342020296f, -0.98480779f, -0.64278741f,
    1.437316861f, 2.202097071f, 0.764780024f, -1.437317111f, -2.202097014f, -0.764779717f
};

// What ray `ray` weighs for a surface facing (nx, ny, nz): how square the surface faces it against how square a level one
// would, so a trunk's side towards a clearing sees the clearing's sky and its side towards a wood that wood; a surface
// facing down weighs them alike. It reads no map: what the rays find may be worked out apart from the surface that weighs them.
// The cosine between the normal and the ray over the ray's own with the up, its run against its rise as it is.
SFE_SKY_COVER_FN float sfeSkyCoverRayWeight(uint ray, float nx, float ny, float nz) {
    return max(nx * kSfeSkyCoverRunX[ray] + ny + nz * kSfeSkyCoverRunZ[ray], 0.0f) + 0.05f;
}

#ifdef SFE_SKY_COVER_OPEN
// How open ray `ray` out of (px, py, pz) is, nothing lower than `lift` metres over the point counted: as open as the least
// open of its taps (the map knows a crown by its top alone, and a gap in it goes right through), asking no further once
// one has shut it.
SFE_SKY_COVER_FN float sfeSkyCoverRay(uint ray, float px, float py, float pz, float lift) {
    float runX = kSfeSkyCoverRunX[ray];
    float runZ = kSfeSkyCoverRunZ[ray];
    float open = 1.0f;
    for (uint tap = 0u; tap < 8u && open > 0.0f; ++tap) {
        float h = lift * sfeSkyCoverRise(tap);
        open = min(open, SFE_SKY_COVER_OPEN(px + runX * h, py + h, pz + runZ * h));
    }
    return open;
}

// The share of the sky's light that reaches a surface at (px, py, pz) facing (nx, ny, nz) past what stands over it,
// nothing lower than `lift` metres over it counted: 1 under the open sky, 0 under a roof with no gap. The rays, each as
// open as sfeSkyCoverRay finds it, weighed by sfeSkyCoverRayWeight.
SFE_SKY_COVER_FN float sfeSkyCoverOpen(float px, float py, float pz, float nx, float ny, float nz, float lift) {
    float open = 0.0f;
    float weights = 0.0f;
    for (uint ray = 0u; ray < SFE_SKY_COVER_RAYS; ++ray) {
        float w = sfeSkyCoverRayWeight(ray, nx, ny, nz);
        open += w * sfeSkyCoverRay(ray, px, py, pz, lift);
        weights += w;
    }
    return open / weights;
}
#endif

// A ray's openness kept in 6 bits, five rays to a 32-bit word (four words hold the 18), and read back: off by at most
// 1/126 a ray, and the share they make by no more.
SFE_SKY_COVER_FN uint sfeSkyCoverQuantum(float open) {
    return uint(min(max(open, 0.0f), 1.0f) * 63.0f + 0.5f);
}
SFE_SKY_COVER_FN float sfeSkyCoverFromQuantum(uint quantum) {
    return float(quantum & 63u) * (1.0f / 63.0f);
}
#endif
