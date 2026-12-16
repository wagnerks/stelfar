#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_transparent.glsl"

// A refracting interface on an ordinary mesh. The opaque hit estimates the
// distance travelled inside the medium. Tint is linear transmission per metre.
void main() {
    if (sfeNearFaded(gl_FragCoord)) {
        discard;
    }
    SfeMaterial m = sfeMaterials[vMaterial];
    vec2 uv = gl_FragCoord.xy / params.resolution;
    vec3 V = normalize(params.viewPos - FragPos);
    vec3 N = TBN[2];
    vec3 face = cross(dFdx(FragPos), dFdy(FragPos));
    N = normalize(dot(N, N) > 1e-6 ? N : face);
    if (dot(N, V) < 0.0) {
        N = -N;
    }
    float ior = max(m.ior, 1.0);
    vec3 ray = refract(-V, N, 1.0 / ior);
    float z = textureLod(sceneDepth, uv, 0.0).r;
    vec3 hit = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    float path = z < 1.0 ? length(hit - FragPos) : 0.0;
    vec4 projected = matrices.PV * vec4(FragPos + ray * path, 1.0);
    if (projected.w > 0.0 && path > 0.0) {
        vec2 bent = projected.xy / projected.w * 0.5 + 0.5;
        // A bend onto the foreground would drag its silhouette across the surface.
        if (all(greaterThanEqual(bent, vec2(0.0))) && all(lessThanEqual(bent, vec2(1.0)))) {
            float behind = textureLod(sceneDepth, bent, 0.0).r;
            float surface = 1.0 - gl_FragCoord.z;
            if (behind > surface && behind < 1.0) {
                uv = bent;
                path = length(sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView) - FragPos);
            }
        }
    }
    vec3 transmission = pow(clamp(m.tint, vec3(0.001), vec3(1.0)), vec3(path * max(m.opacity, 0.0)));
    vec3 through = textureLod(sceneCopy, uv, 0.0).rgb * transmission;
    float r = (ior - 1.0) / (ior + 1.0);
    float fresnel = r * r + (1.0 - r * r) * pow(1.0 - clamp(dot(N, V), 0.0, 1.0), 5.0);
    vec3 reflected = textureLod(prefilterMap, reflect(-V, N), 0.0).rgb;
    // Colour already contains the background. Blending it a second time would dilute absorption.
    FragColor = vec4(mix(through, reflected, fresnel), 1.0);
}
