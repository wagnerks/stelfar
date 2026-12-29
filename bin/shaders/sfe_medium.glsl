#ifndef SFE_MEDIUM_GLSL
#define SFE_MEDIUM_GLSL
#include "sfe_shared.glsl"
// Shared with C++: renderModule/renderPasses/MediaPass.cpp is its home (renderModule/GpuShared.h).

// A MediumComponent as media.fs reads it (MediaPass.cpp): docs/primitives.md, Media.
struct SfeMedium {
    vec4 originRadius; // xyz its transform's origin, w a shell's outer radius
    vec4 optical;      // a shell's inner radius, a layer's scale height (0 even), scattering and absorption per metre
    vec4 tintPhase;    // rgb the colour its scattered light takes, a the phase's anisotropy
    vec4 axisShape;    // xyz a layer's axis away from its plane, w the shape: 0 layer, 1 shell, 2 box
    vec4 noise;        // xyz the pattern's drift, world metres a second, w its strength
    vec4 noiseScale;   // x metres across the pattern, 0 none
    vec4 toLocal[3];   // a box's world-to-local rows
};

// The other lights and the media media.fs takes at most.
const int kSfeMediaOtherLights = 3;
const int kSfeMedia = 16;

#ifndef SFE_SHARED_TYPES
float sfePhase(float mu, float g) {
    float d = max(1.0 + g*g - 2.0*g*clamp(mu, -1.0, 1.0), 1e-4);
    return (1.0 - g*g) / (12.56637061 * d * sqrt(d));
}

// The length inside the sphere, clipped at the eye and at the visible surface.
// Project onto the ray first to avoid subtracting squared distances to a distant centre.
float sfeChord(float along, float perpendicular2, float radius, float reach) {
    float halfChord = sqrt(max(radius*radius - perpendicular2, 0.0));
    return max(min(reach, along + halfChord) - max(0.0, along - halfChord), 0.0);
}

// The ray's length through the medium from the eye to `reach`, each metre weighed by its density there against the
// density at the layer's plane: the optical depth over the medium's own coefficients.
float sfeMediumLength(SfeMedium m, vec3 eye, vec3 dir, float reach) {
    int shape = int(m.axisShape.w + 0.5);
    if (shape == 1) {
        vec3 delta = m.originRadius.xyz - eye;
        float along = dot(delta, dir);
        vec3 perpendicular = delta - along * dir;
        float d2 = dot(perpendicular, perpendicular);
        return max(0.0, sfeChord(along, d2, m.originRadius.w, reach) - sfeChord(along, d2, m.optical.x, reach));
    }
    if (shape == 2) {
        vec3 o = vec3(dot(m.toLocal[0], vec4(eye, 1.0)), dot(m.toLocal[1], vec4(eye, 1.0)), dot(m.toLocal[2], vec4(eye, 1.0)));
        vec3 d = vec3(dot(m.toLocal[0].xyz, dir), dot(m.toLocal[1].xyz, dir), dot(m.toLocal[2].xyz, dir));
        vec3 inv = 1.0 / mix(d, vec3(1e-12), lessThan(abs(d), vec3(1e-12)));
        vec3 a = (vec3(-0.5) - o) * inv;
        vec3 b = (vec3(0.5) - o) * inv;
        vec3 lo3 = min(a, b);
        vec3 hi3 = max(a, b);
        float lo = max(max(lo3.x, lo3.y), max(lo3.z, 0.0));
        float hi = min(min(hi3.x, hi3.y), min(hi3.z, reach));
        return max(hi - lo, 0.0);
    }
    // A layer: clipped at its plane, integrated from the denser end, the level ray's limit taken without cancellation.
    vec3 axis = m.axisShape.xyz;
    float h0 = dot(eye - m.originRadius.xyz, axis);
    float k = dot(dir, axis);
    float lo = 0.0, hi = reach;
    if (k > 0.0) lo = max(lo, -h0 / k);
    else if (k < 0.0) hi = min(hi, -h0 / k);
    else if (h0 < 0.0) return 0.0;
    if (hi <= lo) return 0.0;
    float scale = m.optical.y;
    if (scale <= 0.0) return hi - lo;
    float bottom = max(0.0, min(h0 + lo * k, h0 + hi * k));
    float x = abs(k) * (hi - lo) / scale;
    float average = x < 0.001 ? 1.0 - 0.5*x : (1.0 - exp(-x)) / x;
    return (hi - lo) * exp(-bottom / scale) * average;
}

// The same to the background, where nothing is drawn. Seen below the horizon, past the edge of what is, the plane a layer
// lies on is no surface the ray ends at: what is behind is as far off as at the horizon, through as much of the layer as the
// level ray goes, where that is more than the way down to the plane. Cut off there, the bare sky lay round a small world as
// a bright strip under the haze of its horizon.
float sfeMediumToBackground(SfeMedium m, vec3 eye, vec3 dir, float reach) {
    float through = sfeMediumLength(m, eye, dir, reach);
    if (int(m.axisShape.w + 0.5) == 0) {
        float down = dot(dir, m.axisShape.xyz);
        vec3 level = dir - m.axisShape.xyz * down;
        if (down < 0.0 && dot(level, level) > 1e-8) {
            through = max(through, sfeMediumLength(m, eye, normalize(level), reach));
        }
    }
    return through;
}
#endif
#endif
