#ifndef SFE_SKY_COVER_MAP_GLSL
#define SFE_SKY_COVER_MAP_GLSL
// The map of what stands over the scene (SkyCoverPass) read for the rule of how much sky it leaves (sfe_sky_cover.glsl):
// the includer declares the map, `uniform sampler2DShadow skyCoverMap`, and defines SFE_SKY_COVER_MATRIX, world to it
// (SkyCoverPass::matrix()), first.

// The share of the map round (x, z) with nothing higher than y: compared, filtered over the four texels round it. Past
// its edge, the open sky.
float sfeSkyCoverTap(float x, float y, float z) {
    vec4 at = SFE_SKY_COVER_MATRIX * vec4(x, y, z, 1.0);
    vec2 uv = at.xy * 0.5 + 0.5;
    if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
        return 1.0;
    }
    return texture(skyCoverMap, vec3(uv, clamp(at.z * 0.5 + 0.5, 0.0, 1.0)));
}
#define SFE_SKY_COVER_OPEN(x, y, z) sfeSkyCoverTap(x, y, z)
#include "sfe_sky_cover.glsl"
#endif
