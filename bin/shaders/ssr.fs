#version 450 core
#include "sfe.glsl"
#include "sfe_ssr_block.glsl"
#include "sfe_lod.glsl"
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 6)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2D gAlbedoSpec;
layout(SFE_SET(0, 4)) uniform sampler2D sceneColor;

layout(SFE_SET(0, 3), std140) uniform SsrParams {
    SfeSsrBlock params;
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

// The reflections of what is drawn, marched at half size (SSRPass): a texel for the full-size pixel at twice its
// place up to 2160 lines, four times from there (sfeHalfSizePixels: as many as a screen 1080 lines high marches),
// written as the reflection times how much of it shows and, in alpha, that share, for ssr_apply.fs to lay
// over the picture (nothing where nothing is reflected). At full size, a pixel each, the march was most of the
// pass on a meadow, and the picture was copied whole for the few pixels it changed.
const int STEPS = 32;
const int REFINE = 6;

vec3 fresnelSchlick(float cosTheta, vec3 F0) {
    return F0 + (1.0 - F0) * pow(clamp(1.0 - cosTheta, 0.0, 1.0), 5.0);
}

float screenFade(vec2 uv) {
    vec2 fade = smoothstep(0.0, 0.12, uv) * smoothstep(0.0, 0.12, 1.0 - uv);
    return fade.x * fade.y;
}

// The view distance of what the scene shows at `uv`, straight from the depth buffer: the TAA jitter only moves x and
// y, so the jittered projection's depth terms are the plain ones. Negative where nothing was drawn.
float sceneViewZ(vec2 uv) {
    float depth = textureLod(sceneDepth, uv, 0.0).r;
    if (depth >= 1.0) {
        return -1.0;
    }
    return matrices.projection[3][2] / ((depth * 2.0 - 1.0) + matrices.projection[2][2]);
}

bool project(vec4 clip, out vec2 uv) {
    if (clip.w <= 1e-4) {
        return false;
    }
    uv = clip.xy / clip.w * 0.5 + 0.5;
    return uv.x >= 0.0 && uv.x <= 1.0 && uv.y >= 0.0 && uv.y <= 1.0;
}

bool closerThanSurface(float rayViewZ, float sampledViewZ, float thickness) {
    float dz = rayViewZ - sampledViewZ;
    return dz > 0.0 && dz < thickness;
}

void main() {
    const vec2 TexCoords = (floor(gl_FragCoord.xy) * float(sfeHalfSizePixels(params.resolution.y)) + 0.5)
        / max(params.resolution, vec2(1.0));
    // Roughness first: in a forest almost nothing is glossy enough, and that is one texel against a march.
    vec4 albedoSample = texture(gAlbedoSpec, TexCoords);
    float roughness = clamp(albedoSample.a, 0.04, 1.0);
    if (roughness > 0.72) {
        FragColor = vec4(0.0);
        return;
    }
    vec3 worldPos = sfeScenePosition(sceneDepth, TexCoords, matrices.invProjection, matrices.invView);
    if (dot(worldPos, worldPos) < 1e-6) {
        FragColor = vec4(0.0);
        return;
    }
    vec3 albedo = albedoSample.rgb;
    vec4 pbr = texture(gMaterial, TexCoords);
    // Hair mirrors in a band across its strands (kSfeShadeHair), and fur's strands shut the picture out of each other:
    // seen edge on, a lock was a mirror of the road behind it.
    if (sfeIsFur(pbr)) {
        FragColor = vec4(0.0);
        return;
    }
    float metallic = pbr.x;
    float specFactor = pbr.y;

    vec3 N = normalize(texture(gNormal, TexCoords).rgb);
    vec3 V = normalize(params.viewPos - worldPos);
    float NdotV = clamp(dot(N, V), 0.0, 1.0);
    vec3 R = reflect(-V, N);
    if (dot(R, N) < 0.02) {
        FragColor = vec4(0.0);
        return;
    }

    vec3 F0 = mix(vec3(0.04 * specFactor), albedo, metallic);
    vec3 F = fresnelSchlick(NdotV, F0);
    float gloss = 1.0 - roughness;
    vec3 specW = F * (gloss * gloss);
    if (max(specW.r, max(specW.g, specW.b)) < 0.018) {
        FragColor = vec4(0.0);
        return;
    }

    float maxDist = max(params.maxDistance, 1.0);
    float stepLen = max(maxDist / float(STEPS), 0.08);
    stepLen *= mix(0.96, 1.04, sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u));
    float thickness = max(params.thickness, stepLen * 1.25);

    // The march by its distance along R: the ray's clip position and view distance are linear in it, so each step is
    // additions and one depth fetch instead of five matrix products.
    float start = 0.08 + sfeInterleavedGradientNoise(gl_FragCoord.yx, 0u) * 0.04;
    vec4 clipAt = matrices.PV * vec4(worldPos + R * start, 1.0);
    vec4 clipAlong = matrices.PV * vec4(R, 0.0);
    float viewZAt = -(matrices.view * vec4(worldPos + R * start, 1.0)).z;
    float viewZAlong = -(matrices.view * vec4(R, 0.0)).z;
    float along = 0.0;
    vec2 hitUV = TexCoords;
    bool hit = false;

    for (int i = 0; i < STEPS; ++i) {
        float before = along;
        along += stepLen;
        if (start + along > maxDist) {
            break;
        }

        vec2 uv;
        if (!project(clipAt + clipAlong * along, uv)) {
            break;
        }

        float sampledZ = sceneViewZ(uv);
        if (sampledZ < 0.0) {
            continue;
        }
        if (!closerThanSurface(viewZAt + viewZAlong * along, sampledZ, thickness)) {
            continue;
        }

        hit = true;
        hitUV = uv;
        float lo = before;
        float hi = along;
        for (int k = 0; k < REFINE; ++k) {
            float mid = 0.5 * (lo + hi);
            vec2 midUV;
            if (!project(clipAt + clipAlong * mid, midUV)) {
                break;
            }
            float midZ = sceneViewZ(midUV);
            if (midZ >= 0.0 && closerThanSurface(viewZAt + viewZAlong * mid, midZ, thickness)) {
                hi = mid;
                hitUV = midUV;
            } else {
                lo = mid;
            }
        }
        break;
    }

    if (!hit) {
        FragColor = vec4(0.0);
        return;
    }

    float uvLen = length((hitUV - TexCoords) * max(params.resolution, vec2(1.0)));
    if (uvLen < 2.5) {
        FragColor = vec4(0.0);
        return;
    }

    vec3 hitPos = sfeScenePosition(sceneDepth, hitUV, matrices.invProjection, matrices.invView);
    vec3 hitN = normalize(texture(gNormal, hitUV).rgb);
    if (dot(hitN, -R) < 0.05) {
        FragColor = vec4(0.0);
        return;
    }

    vec3 reflected = texture(sceneColor, hitUV).rgb;
    float travel = clamp(distance(worldPos, hitPos) / maxDist, 0.0, 1.0);
    vec3 vis = specW * screenFade(hitUV) * (1.0 - travel * travel);
    // For ssr_apply.fs, blended as the picture times one less the alpha, plus the colour: the picture mixed towards the
    // reflection by `vis`, which only a metal colours.
    vis = clamp(vis, 0.0, 1.0);
    FragColor = vec4(reflected * vis, max(vis.r, max(vis.g, vis.b)));
}
