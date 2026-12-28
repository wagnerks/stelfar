#ifndef SFE_DECALS_GLSL
#define SFE_DECALS_GLSL
#include "sfe_shared.glsl"
// Decals (renderModule/Decals.h): pictures laid on a surface, worked into its colour, normal, roughness and metalness
// where the surface works those out, before the application's own look goes over it. Every pipeline that compiles an
// application's hook lays out and binds the user frame set, which these are in.
// Shared with C++: renderModule/DecalGrid.h is its home (renderModule/GpuShared.h).

struct SfeDecal {
    vec4 rows[3];  // the set's space to the box's, -1..1 across it
    vec4 tint;     // linear, a: strength
    vec4 params;   // picture, roughness (under 0 leaves the surface's), metallic (the same), relief
    vec4 more;     // sharp, cover
};

#ifndef SFE_SHARED_TYPES
#include "sfe_fragment_pixels.glsl"
layout(SFE_SET(3, 96), std430) readonly buffer SfeDecalRecords {
    SfeDecal sfeDecalRecords[];
};
layout(SFE_SET(3, 97), std430) readonly buffer SfeDecalGrid {
    uint sfeDecalGrid[];  // DecalGrid.h says what is where
};
layout(SFE_SET(3, 98)) uniform sampler2DArray sfeDecalPictures;

const uint kSfeWorldDecals = 1u;  // the world's set (Decals::kWorld)

// How much of this pixel the decals cover, 0 none to 1 all, once sfeDecals has run: what of the surface's own light lies
// under them (sfe_gbuffer_surface.glsl).
float sfeDecalCovered = 0.0;

// `p` is the point in the set's space (a model's rest position, or the world position), `world` the same point in the
// world. The set's decals over the surface, the later ones on top. `flatN` is the surface's normal without its own relief
// (its normal map): a decal's `cover` turns N that far towards it under the picture.
void sfeDecals(uint set, vec3 p, vec3 world, vec3 flatN, inout vec3 albedo, inout vec3 N, inout float roughness, inout float metallic) {
    if (set == 0u || set > sfeDecalGrid[0]) {
        return;
    }
    uint head = sfeDecalGrid[set];
    uvec3 dims = uvec3(sfeDecalGrid[head + 4u], sfeDecalGrid[head + 5u], sfeDecalGrid[head + 6u]);
    if (dims.x == 0u) {
        return;
    }
    // Here, before anything differs from one pixel to the next: a derivative inside the branches below would be undefined.
    // Over one pixel, though a fragment shades a block of them.
    vec2 pixels = sfeFragmentPixels();
    vec3 dpx = dFdx(p) / pixels.x;
    vec3 dpy = dFdy(p) / pixels.y;
    vec3 wx = dFdx(world) / pixels.x;
    vec3 wy = dFdy(world) / pixels.y;
    // The face's normal in the set's space, on the side of the surface's own: which way round a cross of derivatives
    // comes out depends on the backend and on which side is seen, and the two are the same in both spaces.
    vec3 face = cross(dpx, dpy);
    if (dot(cross(wx, wy), N) < 0.0) {
        face = -face;
    }
    face /= max(length(face), 1e-12);

    vec3 low = vec3(uintBitsToFloat(sfeDecalGrid[head]), uintBitsToFloat(sfeDecalGrid[head + 1u]), uintBitsToFloat(sfeDecalGrid[head + 2u]));
    ivec3 c = ivec3(floor((p - low) * uintBitsToFloat(sfeDecalGrid[head + 3u])));
    if (c.x < 0 || c.y < 0 || c.z < 0 || uint(c.x) >= dims.x || uint(c.y) >= dims.y || uint(c.z) >= dims.z) {
        return;
    }
    uint cell = sfeDecalGrid[sfeDecalGrid[head + 7u] + uint(c.x) + dims.x * (uint(c.y) + dims.y * uint(c.z))];
    uint count = cell >> 24u;
    uint list = cell & 0x00FFFFFFu;
    for (uint i = 0u; i < count; ++i) {
        uint record = sfeDecalGrid[list + i];
        vec4 r0 = sfeDecalRecords[record].rows[0];
        vec4 r1 = sfeDecalRecords[record].rows[1];
        vec4 r2 = sfeDecalRecords[record].rows[2];
        vec3 q = vec3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w);
        if (abs(q.x) >= 1.0 || abs(q.y) >= 1.0 || abs(q.z) >= 1.0) {
            continue;
        }
        // What faces away from it does not take it: the far side of a sheet inside its box.
        float keep = smoothstep(0.1, 0.4, dot(face, normalize(r2.xyz))) * (1.0 - smoothstep(0.75, 1.0, abs(q.z)));
        if (keep <= 0.0) {
            continue;
        }
        vec4 params = sfeDecalRecords[record].params;
        vec4 tint = sfeDecalRecords[record].tint;
        vec2 uv = vec2(q.x, -q.y) * 0.5 + 0.5;
        vec2 dx = vec2(dot(r0.xyz, dpx), -dot(r1.xyz, dpx)) * 0.5;
        vec2 dy = vec2(dot(r0.xyz, dpy), -dot(r1.xyz, dpy)) * 0.5;
        vec4 picture = textureGrad(sfeDecalPictures, vec3(uv, params.x), dx, dy);
        float sharp = sfeDecalRecords[record].more.x;
        float a = mix(picture.a, smoothstep(0.35, 0.65, picture.a), sharp) * tint.a * keep;
        if (a <= 0.003) {
            continue;
        }
        sfeDecalCovered += a * (1.0 - sfeDecalCovered);
        albedo = mix(albedo, pow(picture.rgb, vec3(2.2)) * tint.rgb, a);
        if (params.y >= 0.0) {
            roughness = mix(roughness, params.y, a);
        }
        if (params.z >= 0.0) {
            metallic = mix(metallic, params.z, a);
        }
        float cover = sfeDecalRecords[record].more.y;
        if (cover > 0.0) {
            N = normalize(mix(N, flatN, clamp(a * cover, 0.0, 1.0)));
        }
        if (params.w != 0.0) {
            // How its alpha climbs across the surface, along the picture's two ways as they lie in the world.
            float e = max(max(length(dx), length(dy)), 1.0 / 512.0);
            float du = textureGrad(sfeDecalPictures, vec3(uv + vec2(e, 0.0), params.x), dx, dy).a - textureGrad(sfeDecalPictures, vec3(uv - vec2(e, 0.0), params.x), dx, dy).a;
            float dv = textureGrad(sfeDecalPictures, vec3(uv + vec2(0.0, e), params.x), dx, dy).a - textureGrad(sfeDecalPictures, vec3(uv - vec2(0.0, e), params.x), dx, dy).a;
            vec3 perpY = cross(wy, N);
            vec3 perpX = cross(N, wx);
            vec3 T = perpY * dx.x + perpX * dy.x;
            vec3 B = perpY * dx.y + perpX * dy.y;
            float scale = max(max(dot(T, T), dot(B, B)), 1e-18);
            N = normalize(N - (T * du + B * dv) * params.w * keep / sqrt(scale));
        }
    }
}

// A surface whose own relief no decal covers: N is its normal as it is.
void sfeDecals(uint set, vec3 p, vec3 world, inout vec3 albedo, inout vec3 N, inout float roughness, inout float metallic) {
    sfeDecals(set, p, world, N, albedo, N, roughness, metallic);
}

#endif
#endif
