// How a face reflects light (Cook-Torrance, GGX) and how much of the sun reaches it: the scene's (deferred_shading.fs),
// and whatever is lit as the scene is (particle_liquid_surface.fs).
#include "sfe_fresnel.glsl"

const float PI = 3.14159265;
const float MAX_REFLECTION_LOD = 4.0;

float distributionGGX(vec3 N, vec3 H, float roughness) {
    float a = roughness * roughness;
    float a2 = a * a;
    float NdotH = max(dot(N, H), 0.0);
    float NdotH2 = NdotH * NdotH;
    float denom = NdotH2 * (a2 - 1.0) + 1.0;
    return a2 / (PI * denom * denom);
}

float geometrySchlickGGX(float NdotV, float roughness) {
    float r = roughness + 1.0;
    float k = (r * r) / 8.0;
    return NdotV / (NdotV * (1.0 - k) + k);
}

float geometrySmith(vec3 N, vec3 V, vec3 L, float roughness) {
    float NdotV = max(dot(N, V), 0.0);
    float NdotL = max(dot(N, L), 0.0);
    return geometrySchlickGGX(NdotV, roughness) * geometrySchlickGGX(NdotL, roughness);
}

// f90: how far the reflectance may rise at grazing angles. 1 for anything with a normal specular level; a surface that
// asks for less (grass, soil) keeps its grazing highlight down too instead of turning into a white sheen against the sun.
// Of a light that is a ball, `size` its radius over how far it is: what it draws on a mirror is as wide as itself and as
// much dimmer, not a point (Karis 2013: the lobe widened, its light kept). 0 a point.
vec3 cookTorranceBall(vec3 N, vec3 V, vec3 L, vec3 albedo, vec3 F0, float roughness, float metallic, vec3 radiance, float f90, float size) {
    float drawn = roughness;
    float share = 1.0;
    if (size > 0.0) {
        float alpha = max(roughness * roughness, 1e-3);
        float wide = min(alpha + 0.5 * size, 1.0);
        drawn = sqrt(wide);
        share = (alpha / wide) * (alpha / wide);
    }
    vec3 H = normalize(V + L);
    float NdotL = max(dot(N, L), 0.0);
    float NDF = distributionGGX(N, H, drawn) * share;
    float G = geometrySmith(N, V, L, roughness);
    vec3 F = F0 + (max(vec3(f90), F0) - F0) * pow(clamp(1.0 - max(dot(H, V), 0.0), 0.0, 1.0), 5.0);
    vec3 specular = (NDF * G * F) / max(4.0 * max(dot(N, V), 0.0) * NdotL, 0.001);
    vec3 kD = (vec3(1.0) - F) * (1.0 - metallic);
    return (kD * albedo / PI + specular) * radiance * NdotL;
}

vec3 cookTorrance(vec3 N, vec3 V, vec3 L, vec3 albedo, vec3 F0, float roughness, float metallic, vec3 radiance, float f90) {
    return cookTorranceBall(N, V, L, albedo, F0, roughness, metallic, radiance, f90, 0.0);
}

// What hair going `T` (root to tip) mirrors of light from L into the eye: a strand mirrors it into a cone round itself, so
// the light lies in a band across hair, where the way half between the light and the eye is square to it. After
// Marschner's two lobes: off the outside of the strand, white, its band moved towards the root as the scales of a hair
// lift; and off its far side inside, twice as wide, in the hair's colour, towards the tip. `roughness` how wide.
vec3 sfeHairSheen(vec3 T, vec3 V, vec3 L, vec3 albedo, float roughness) {
    const float wide = mix(0.08, 0.45, clamp(roughness, 0.0, 1.0));
    const float tilt = asin(clamp(dot(T, normalize(V + L)), -1.0, 1.0));
    const float outer = (tilt + 0.09) / wide;
    const float inner = (tilt - 0.13) / (2.0 * wide);
    const float peak = 0.3989 / wide;
    const vec3 colour = sqrt(albedo / max(max(albedo.r, max(albedo.g, albedo.b)), 1e-4) * max(albedo, vec3(1e-4)));
    return 0.25 * peak * (0.05 * exp(-0.5 * outer * outer) + 0.25 * colour * exp(-0.5 * inner * inner));
}

// How much of the sun reaches a face: as much as the shadows let through (`shadow`), and a side turned away from it
// (`NdotL`, the face's normal on the way to the sun) as much out of it as one under a cast shadow, by
// `shadowIntensity`, over a wide range of angles: a normal map's bumps swing the normal across the terminator, and a
// narrow one cut hard black blotches into a sunlit trunk. What the light comes through, `NdotL` 1.
float sfeSunReaching(float shadow, float NdotL, float shadowIntensity) {
    return min(shadow, 1.0 - shadowIntensity * (1.0 - smoothstep(-0.35, 0.3, NdotL)));
}
