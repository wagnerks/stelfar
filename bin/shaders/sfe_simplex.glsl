#ifndef SFE_SIMPLEX_GLSL
#define SFE_SIMPLEX_GLSL
// Noise in space with its own slope (after Perlin's simplex noise and Gustavson's derivatives of it), for a pattern laid
// through a solid body. Unlike value noise on a square lattice (sfe.glsl's sfeValueNoise), whose lone low octave shows its
// cells as soft squares close up, it has no way of its own; and its slope is worked out with it, exact at every pixel, so
// a relief made of it is smooth however near it is seen: a slope taken from the neighbouring pixels (dFdx) is one for each
// two by two of them, and showed as steps.

uint sfeCellHash3(ivec3 cell) {
    uvec3 v = uvec3(cell) * uvec3(1664525u, 1013904223u, 2654435761u);
    uint h = v.x ^ (v.y * 747796405u) ^ (v.z * 3432918353u) ^ 2891336453u;
    h ^= h >> 16u;
    h *= 2246822519u;
    h ^= h >> 13u;
    h *= 3266489917u;
    h ^= h >> 16u;
    return h;
}

// One corner's share at `x` from it: xyz its slope, w its value.
vec4 sfeSimplexCorner(ivec3 cell, vec3 x) {
    float near = max(0.5 - dot(x, x), 0.0);
    uint h = sfeCellHash3(cell);
    vec3 way = vec3(uvec3(h, h >> 10u, h >> 20u) & 1023u) / 511.5 - 1.0;
    float along = dot(way, x);
    float near2 = near * near;
    return vec4(near2 * near2 * way - 8.0 * near2 * near * along * x, near2 * near2 * along);
}

// The noise at `p`: w round 0, its spread (a standard deviation) 1, xyz how fast it rises each way there. Its grain is
// about one across.
const float kSfeSimplexSpread = 276.8;
vec4 sfeSimplex(vec3 p) {
    vec3 cell = floor(p + (p.x + p.y + p.z) / 3.0);
    vec3 a = p - cell + (cell.x + cell.y + cell.z) / 6.0;
    vec3 more = step(a.yzx, a.xyz);
    vec3 less = 1.0 - more;
    vec3 second = min(more, less.zxy);
    vec3 third = max(more, less.zxy);
    ivec3 c = ivec3(cell);
    vec4 sum = sfeSimplexCorner(c, a)
             + sfeSimplexCorner(c + ivec3(second), a - second + 1.0 / 6.0)
             + sfeSimplexCorner(c + ivec3(third), a - third + 1.0 / 3.0)
             + sfeSimplexCorner(c + 1, a - 0.5);
    return sum * kSfeSimplexSpread;
}

// Octaves of it, each twice as fine and half as strong as the last and turned against it; its spread 1 with any number.
vec4 sfeSimplexFbm(vec3 p, int octaves) {
    const mat3 kTurn = mat3(0.0, 1.6, 1.2, -1.6, 0.72, -0.96, -1.2, -0.96, 1.28);
    mat3 turned = mat3(1.0);
    vec4 sum = vec4(0.0);
    float strength = 1.0;
    float spread = 0.0;
    for (int i = 0; i < octaves; ++i) {
        vec4 n = sfeSimplex(p);
        sum += strength * vec4(n.xyz * turned, n.w);
        spread += strength * strength;
        p = kTurn * p + vec3(3.1, 7.7, 5.3);
        turned = kTurn * turned;
        strength *= 0.5;
    }
    return sum / sqrt(spread);
}

#endif
