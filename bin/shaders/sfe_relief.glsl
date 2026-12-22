#ifndef SFE_RELIEF_GLSL
#define SFE_RELIEF_GLSL
// A surface's relief from its heights (SFE::Relief, SfeMaterial::relief): parallax occlusion -- the texture coordinates
// moved to where the eye's ray, gone into the surface, meets the heights -- its own shadow traced towards the sun, and
// how far the mesh is moved by them where it is displaced (g_buffer_relief.tese). For anything that draws a surface with
// a height map: the G-buffer's surface (sfe_gbuffer_surface.glsl), or an application's own shader.
//
// The heights h run 0..1 over `depth` metres; the mesh lies at h = `mid`, so a point of the relief stands (h - mid) *
// depth along the surface's normal.
#include "sfe_lod.glsl"

// How the texture coordinates change across the surface at a pixel: gradU and gradV, the coordinates a metre, lying in
// the plane at right angles to `normal`. Taken from the pixel's own derivatives, so they hold for any mesh whatever its
// tangents, and exactly as its coordinates are laid (the steeper, the finer). `place` should be small numbers: metres
// from the model's origin (vSurface), not the world's, whose float steps at a kilometre are a tenth of a pixel up close.
struct SfeReliefFrame {
    vec3 gradU;
    vec3 gradV;
    vec3 normal;
};

// Derivatives are a fragment shader's alone: a shader of another stage (g_buffer_relief.tese) defines
// SFE_RELIEF_NO_DERIVATIVES before it includes this file and goes without the frame.
#ifndef SFE_RELIEF_NO_DERIVATIVES
SfeReliefFrame sfeReliefFrame(vec3 place, vec2 uv, vec3 normal) {
    vec3 dp1 = dFdx(place);
    vec3 dp2 = dFdy(place);
    vec2 duv1 = dFdx(uv);
    vec2 duv2 = dFdy(uv);
    SfeReliefFrame frame;
    frame.normal = normalize(normal);
    vec3 across2 = cross(dp2, frame.normal);
    vec3 across1 = cross(frame.normal, dp1);
    float det = dot(dp1, across2);
    float inv = abs(det) > 1e-24 ? 1.0 / det : 0.0;
    frame.gradU = (across2 * duv1.x + across1 * duv2.x) * inv;
    frame.gradV = (across2 * duv1.y + across1 * duv2.y) * inv;
    return frame;
}
#endif

// Where the eye's ray met the heights: its texture coordinates, its height there (0..1), and how far along the ray from
// the mesh it lies, metres (into the surface positive, out of it, where the relief stands out, negative).
struct SfeReliefHit {
    vec2 uv;
    float height;
    float along;
};

// One height: `component` the map's channel, 0 red to 3 alpha, plus 4 to read it the other way up, 1 - h (a depth map:
// SFE::Relief::invert). Read with the pixel's own derivatives (dx, dy), not the moved coordinates': those jump where the
// ray goes over an edge of the relief, and the jump would pick the map's coarsest level.
float sfeReliefValue(int component, vec4 texel) {
    float h = texel[component & 3];
    return (component & 4) != 0 ? 1.0 - h : h;
}
float sfeReliefAt(sampler2D heights, int component, vec2 uv, vec2 dx, vec2 dy) {
    return sfeReliefValue(component, textureGrad(heights, uv, dx, dy));
}

// The ray from the eye through the mesh's point at `uv` (toEye of unit length) marched down through the heights from the
// highest (1) to the lowest (0), at most `steps` steps (seen edge-on; a quarter of them seen square on), and the crossing
// found between the last step above and the first below. The coordinates move (h - mid) * depth / cos along the eye's
// way across the surface; seen nearly edge-on the cosine is held off 0.08, where the relief would stretch away without
// end.
SfeReliefHit sfeReliefParallax(sampler2D heights, int component, vec2 uv, vec2 dx, vec2 dy, SfeReliefFrame frame, vec3 toEye,
    float depth, float mid, float steps) {
    SfeReliefHit hit;
    hit.uv = uv;
    hit.height = mid;
    hit.along = 0.0;
    float facing = dot(toEye, frame.normal);
    if (depth <= 0.0 || facing <= 0.0) {
        return hit;
    }
    facing = max(facing, 0.08);
    // The coordinates' change for a whole unit of height along the ray, towards the eye.
    vec2 perHeight = vec2(dot(toEye, frame.gradU), dot(toEye, frame.gradV)) * (depth / facing);
    float count = clamp(floor(mix(steps, max(4.0, steps * 0.25), facing)), 1.0, 128.0);
    float step = 1.0 / count;
    float above = 1.0;
    float surfaceAbove = sfeReliefAt(heights, component, uv + (above - mid) * perHeight, dx, dy);
    float level = above;
    float surfaceHere = surfaceAbove;
    for (float i = 0.0; i < count; i += 1.0) {
        if (surfaceHere >= level) {
            break;
        }
        above = level;
        surfaceAbove = surfaceHere;
        level -= step;
        surfaceHere = sfeReliefAt(heights, component, uv + (level - mid) * perHeight, dx, dy);
    }
    // Between the last level above the heights and the first under them, where the two lines cross.
    float before = surfaceAbove - above;   // < 0: the ray over the heights
    float after = surfaceHere - level;     // >= 0: under them
    float share = after - before > 1e-6 ? after / (after - before) : 0.0;
    float crossing = level + share * (above - level);
    if (surfaceHere < level) {
        crossing = 0.0; // never met: on the floor
    }
    hit.height = crossing;
    hit.uv = uv + (crossing - mid) * perHeight;
    hit.along = (mid - crossing) * depth / facing;
    return hit;
}

// How much of the sun the relief shuts out at the hit, 0 none to 1 all: its ray towards the sun (toSun, unit) marched up
// from the hit to the highest, the most any height stands over it there, faded with the way gone so a far crest shades
// softly. None where the sun is under the surface's own plane, and less and less as it comes down to it
// (kSfeReliefGrazing of rise): the side turned away is the lighting's and its cast shadows', which dim it as it turns.
// (Wholly shut out there, a smooth ball was cut by a hard line where its normal crossed the sun's plane, its lighting
// still bright on both sides of it.)
const float kSfeReliefGrazing = 0.12;
float sfeReliefShadow(sampler2D heights, int component, SfeReliefHit hit, vec2 dx, vec2 dy, SfeReliefFrame frame, vec3 toSun,
    float depth, float steps) {
    float rise = dot(toSun, frame.normal);
    if (rise <= 0.0 || depth <= 0.0 || hit.height >= 0.999) {
        return 0.0;
    }
    float grazing = smoothstep(0.0, kSfeReliefGrazing, rise);
    rise = max(rise, 0.08);
    vec2 perHeight = vec2(dot(toSun, frame.gradU), dot(toSun, frame.gradV)) * (depth / rise);
    float count = clamp(floor(steps * 0.5), 4.0, 32.0);
    float step = (1.0 - hit.height) / count;
    float shut = 0.0;
    for (float i = 1.0; i <= count; i += 1.0) {
        float level = hit.height + step * i;
        float over = sfeReliefAt(heights, component, hit.uv + (level - hit.height) * perHeight, dx, dy) - level;
        // Over by a twentieth of the depth shuts the sun out wholly; the further along, the softer.
        shut = max(shut, over * 20.0 * (1.0 - (i - 1.0) / count));
    }
    return clamp(shut, 0.0, 1.0) * grazing;
}

// How much of a displaced relief the mesh carries `distance` metres from the eye, 1 to 0 over the last quarter of `far`;
// its parallax takes over the rest (the two of them always the whole relief).
float sfeReliefDisplaced(float distance, float far) {
    return far > 0.0 ? 1.0 - smoothstep(0.75 * far, far, distance) : 0.0;
}

// The metres an edge of `edgePixels` pixels spans `distance` metres from the eye (projectionY the camera's projection's
// [1][1]): the size of the pieces a displaced relief is cut into there. Pixels of a screen 1080 lines high, whatever the
// frame's own (sfeLodPixelsPerUnit, the levels of detail's rule): cut by how big it looks, not by how many pixels the
// frame has, a relief cut to a 4K frame's pixels took four times the pieces of 1080p's for the same look.
float sfeReliefPieceMetres(float edgePixels, float distance, float projectionY) {
    return edgePixels * distance / max(sfeLodPixelsPerUnit(projectionY), 1.0);
}

// How many pieces a displaced relief's tessellation cuts the edge from a to b into: its length over its distance from the
// eye, as the projection makes it pixels, over the pixels an edge should have, up to 64; 1 past `far`, where the
// displacement has given way to the parallax. From the edge's own two ends alone, so the two patches either side of it
// cut it alike and no crack opens; and the camera's in every pass, so a shadow is cut as the surface it falls from.
float sfeReliefEdgeLevel(vec3 a, vec3 b, vec3 eye, float edgePixels, float far, float projectionY) {
    float distance = length(0.5 * (a + b) - eye);
    if (far > 0.0 && distance > far) {
        return 1.0;
    }
    return clamp(length(a - b) / sfeReliefPieceMetres(max(edgePixels, 1.0), max(distance, 0.05), projectionY), 1.0, 64.0);
}

// The level of the height map a displaced vertex reads, at the barycentric `b` of its patch (corners p, coordinates uv,
// the map's texels a unit of the coordinates `texels`): the one whose texels are about as big as the pieces it is cut
// into (`piece` metres), so nothing finer shimmers as they slide over the texels. Worked out from the vertex's own edge
// where it lies on one, from its corner's two edges at a corner, so the patches either side read it at one level and
// move it alike; inside, from all three.
float sfeReliefMeshLod(vec3 p0, vec3 p1, vec3 p2, vec2 uv0, vec2 uv1, vec2 uv2, vec3 b, vec2 texels, float piece) {
    float m0 = length(p1 - p2);
    float m1 = length(p2 - p0);
    float m2 = length(p0 - p1);
    float d0 = m0 > 1e-6 ? length((uv1 - uv2) * texels) / m0 : 0.0;
    float d1 = m1 > 1e-6 ? length((uv2 - uv0) * texels) / m1 : 0.0;
    float d2 = m2 > 1e-6 ? length((uv0 - uv1) * texels) / m2 : 0.0;
    float density = (d0 + d1 + d2) / 3.0;
    if (b.x == 0.0 && b.y == 0.0) {
        density = 0.5 * (d0 + d1);
    } else if (b.y == 0.0 && b.z == 0.0) {
        density = 0.5 * (d1 + d2);
    } else if (b.x == 0.0 && b.z == 0.0) {
        density = 0.5 * (d2 + d0);
    } else if (b.x == 0.0) {
        density = d0;
    } else if (b.y == 0.0) {
        density = d1;
    } else if (b.z == 0.0) {
        density = d2;
    }
    return log2(max(density * piece, 1.0));
}

#endif
