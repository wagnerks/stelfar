#ifndef SFE_SKY_COVER_GLSL
#define SFE_SKY_COVER_GLSL
// How much of the sky's light reaches a point past what stands over it: a wood's crowns over its floor and its trunks, a
// crown's outer leaves over its inner ones. Read off a map of the tops of what casts a shadow, seen from straight above
// (SkyCoverPass): the sky is looked for along rays out of the point, each blocked where the map has a top above it.
// One text for the lighting (deferred_shading.fs) and for C++ (renderModule/SkyCoverRule.h, whose tests hold it to what
// a sky does), so it is written in what GLSL and C++ share -- scalars, uint, f-suffixed literals, no vectors, no
// includes -- and every function is SFE_SKY_COVER_FN. The includer defines SFE_SKY_COVER_OPEN(x, y, z): the share, 0..1,
// of the map round (x, z) whose top is no higher than y.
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

// The share of the sky's light that reaches a surface at (px, py, pz) facing (nx, ny, nz) past what stands over it,
// nothing lower than `lift` metres over it counted: 1 under the open sky, 0 under a roof with no gap. A ray is as open as
// the least open of its taps (the map knows a crown by its top alone, and a gap in it goes right through), and asks no
// further once one has shut it. Rays weigh by how square the surface faces them against how square a level one would, so
// a trunk's side towards a clearing sees the clearing's sky and its side towards a wood that wood; a surface facing down
// weighs them alike.
SFE_SKY_COVER_FN float sfeSkyCoverOpen(float px, float py, float pz, float nx, float ny, float nz, float lift) {
    float open = 0.0f;
    float weights = 0.0f;
    for (uint ring = 0u; ring < 3u; ++ring) {
        float t = sfeSkyCoverRingTan(ring);
        float cosZ = 1.0f / sqrt(1.0f + t * t);
        float sinZ = t * cosZ;
        for (uint a = 0u; a < 6u; ++a) {
            // 60 degrees between a ring's rays, each ring turned a third of that from the one inside it.
            float azimuth = (float(a) + float(ring) / 3.0f) * 1.0471976f;
            float dx = cos(azimuth);
            float dz = sin(azimuth);
            float w = max(nx * sinZ * dx + ny * cosZ + nz * sinZ * dz, 0.0f) / cosZ + 0.05f;
            float ray = 1.0f;
            for (uint tap = 0u; tap < 8u && ray > 0.0f; ++tap) {
                float h = lift * sfeSkyCoverRise(tap);
                ray = min(ray, SFE_SKY_COVER_OPEN(px + dx * h * t, py + h, pz + dz * h * t));
            }
            open += w * ray;
            weights += w;
        }
    }
    return open / weights;
}
#endif
