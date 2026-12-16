#ifndef SFE_MEDIUM_GLSL
#define SFE_MEDIUM_GLSL
struct SfeMedium {
    vec4 originRadius;
    vec4 optical; // inner radius, scale height, scattering and absorption per metre
    vec4 tintPhase;
};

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

float sfeMediumLength(SfeMedium m, vec3 eye, vec3 dir, float reach) {
    vec3 delta = m.originRadius.xyz - eye;
    if (m.originRadius.w > 0.0) {
        float along = dot(delta, dir);
        vec3 perpendicular = delta - along * dir;
        float d2 = dot(perpendicular, perpendicular);
        return max(0.0, sfeChord(along, d2, m.originRadius.w, reach)
                      - sfeChord(along, d2, m.optical.x, reach));
    }
    // Clip both entrance and exit at the base. Integrate from the denser end,
    // including the horizontal limit without cancellation.
    float lo = 0.0, hi = reach;
    if (dir.y > 0.0) lo = max(lo, delta.y / dir.y);
    else if (dir.y < 0.0) hi = min(hi, delta.y / dir.y);
    else if (delta.y > 0.0) return 0.0;
    if (hi <= lo) return 0.0;
    float bottom = max(0.0, min(lo * dir.y, hi * dir.y) - delta.y);
    float x = abs(dir.y) * (hi - lo) / m.optical.y;
    float average = x < 0.001 ? 1.0 - 0.5*x : (1.0 - exp(-x)) / x;
    return (hi - lo) * exp(-bottom / m.optical.y) * average;
}
#endif
