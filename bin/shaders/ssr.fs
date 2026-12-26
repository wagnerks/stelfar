#version 450 core
#include "sfe.glsl"
#include "sfe_ssr_block.glsl"
#include "sfe_fresnel.glsl"
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 6)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2D gAlbedoSpec;
layout(SFE_SET(0, 4)) uniform sampler2D sceneColor;
// The picture blurred by steps: the first a quarter of its pixels each way, each of the rest half the one before (glow_down.fs).
layout(SFE_SET(0, 7)) uniform sampler2D blurred[5];

// The scene's depth by blocks of 2, 4 ... 64 pixels: the nearest and the farthest drawn in each (depth_range.fs).
layout(SFE_SET(0, 8)) uniform sampler2D depthRanges[6];

layout(SFE_SET(0, 3), std140) uniform SsrParams {
    SfeSsrBlock params;
};

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

// The reflections of what is drawn, marched at half size (SSRPass): a texel for the full-size pixel at twice its place up to
// 2160 lines, four times from there (as many as a screen 1080 lines high marches), or as `Graphics/ssr pixels` says. Written as
// the reflection times how much of it shows and, in alpha, how much of the picture it stands in for -- the environment the
// lighting mirrored there -- for ssr_apply.fs to lay over the picture (nothing where nothing is reflected). At full size, a
// pixel each, the march was most of the pass on a meadow, and the picture was copied whole for the few pixels it changed.
const int STEPS = 96;
const int COARSEST = 6;

float screenFade(vec2 uv) {
    vec2 fade = smoothstep(0.0, 0.12, uv) * smoothstep(0.0, 0.12, 1.0 - uv);
    return fade.x * fade.y;
}

// The view distance of a depth of the scene's: the TAA jitter only moves x and y, so the jittered projection's depth terms
// are the plain ones.
float viewZ(float depth) {
    return matrices.projection[3][2] / ((depth * 2.0 - 1.0) + matrices.projection[2][2]);
}

float depthAt(ivec2 pixel) {
    return texelFetch(sceneDepth, clamp(pixel, ivec2(0), ivec2(params.resolution) - 1), 0).r;
}

// The nearest and the farthest drawn in a block of 2^level pixels; x negative where that level has no such block (the odd
// row or column left over at the picture's far edges).
vec2 rangeAt(int level, ivec2 cell) {
    ivec2 size = ivec2(params.resolution) >> level;
    if (any(greaterThanEqual(cell, size))) return vec2(-1.0);
    if (level == 1) return texelFetch(depthRanges[0], cell, 0).xy;
    if (level == 2) return texelFetch(depthRanges[1], cell, 0).xy;
    if (level == 3) return texelFetch(depthRanges[2], cell, 0).xy;
    if (level == 4) return texelFetch(depthRanges[3], cell, 0).xy;
    if (level == 5) return texelFetch(depthRanges[4], cell, 0).xy;
    return texelFetch(depthRanges[5], cell, 0).xy;
}

// Where the ray from `from` along `R` meets what is drawn, no further than `reach` metres. On the screen the ray is a straight
// line in pixels and depth, walked block by block: one it passes wholly in front of, or wholly behind, is stepped over whole,
// the larger the longer it has met nothing, and any other is looked into, down to the pixel. So nothing on its way is missed,
// however thin, and nothing depends on where the steps would have fallen.
bool march(vec3 from, vec3 R, float reach, out vec2 hitUV) {
    hitUV = vec2(0.0);
    vec4 clipFrom = matrices.PV * vec4(from, 1.0);
    vec4 clipAlong = matrices.PV * vec4(R, 0.0);
    // Towards the eye it ends before the eye's plane.
    const float kNear = 0.05;
    if (clipFrom.w <= kNear) {
        return false;
    }
    if (clipFrom.w + clipAlong.w * reach < kNear) {
        reach = (clipFrom.w - kNear) / -clipAlong.w;
    }
    vec4 clipTo = clipFrom + clipAlong * reach;
    vec3 begin = clipFrom.xyz / clipFrom.w * 0.5 + 0.5;
    vec3 along = clipTo.xyz / clipTo.w * 0.5 + 0.5 - begin;
    begin.xy *= params.resolution;
    along.xy *= params.resolution;
    float pixels = length(along.xy);
    if (pixels < 2.0) {
        return false;
    }
    along /= pixels; // a pixel's length of the way
    along.xy = mix(vec2(-1.0), vec2(1.0), greaterThanEqual(along.xy, vec2(0.0))) * max(abs(along.xy), vec2(1e-5));
    vec2 ahead = step(vec2(0.0), along.xy);
    vec2 leaves = (ahead * params.resolution - begin.xy) / along.xy;
    float end = min(pixels, min(leaves.x, leaves.y));
    ivec2 aside = abs(along.x) > abs(along.y) ? ivec2(1, 0) : ivec2(0, 1);

    float at = 1.5; // past the pixel it leaves
    int level = 1;
    for (int i = 0; i < STEPS && at < end; ++i) {
        // A hundredth of a pixel on, so a ray on a block's edge is in the block it goes into.
        float size = float(1 << level);
        ivec2 cell = ivec2(floor((begin.xy + along.xy * at + (ahead * 2.0 - 1.0) * 0.01) / size));
        vec2 edges = ((vec2(cell) + ahead) * size - begin.xy) / along.xy;
        float next = max(min(edges.x, edges.y), at + 0.005);
        float depthIn = begin.z + along.z * at;
        float depthOut = begin.z + along.z * next;
        float nearer = min(depthIn, depthOut);
        float farther = max(depthIn, depthOut);

        if (level > 0) {
            vec2 range = rangeAt(level, cell);
            // Behind by more than what is in the block reaches: less, and it may be the block's own surface it comes to.
            bool over = range.x >= 0.0 && (farther < range.x || nearer > range.y + (range.y - range.x));
            if (over) {
                at = next;
                level = min(level + 1, COARSEST);
            }
            else {
                // Up to the nearest drawn in the block nothing is met.
                if (range.x > depthIn && along.z > 0.0) {
                    at = min((range.x - begin.z) / along.z, next);
                }
                --level;
            }
            continue;
        }

        float depth = depthAt(cell);
        if (depth < 1.0 && farther >= depth) {
            // It went through the surface here if it is no further behind it than the surface itself runs over a pixel, which the
            // nearer of the pixels beside it tells. Come in past the edge of something nearer the eye, it is behind it, and goes on.
            float z = viewZ(depth);
            float runs = min(abs(viewZ(depthAt(cell + aside)) - z), abs(viewZ(depthAt(cell - aside)) - z));
            if (viewZ(nearer) - z <= min(runs, 0.05 * z) + 0.001 * z) {
                vec2 uv = (begin.xy + along.xy * (abs(along.z) > 1e-12 ? clamp((depth - begin.z) / along.z, at, next) : at)) / params.resolution;
                // A face turned away is seen from behind by the ray: what it shows the eye is not what it shows there.
                if (dot(normalize(texelFetch(gNormal, cell, 0).rgb), -R) >= 0.05) {
                    hitUV = uv;
                    return true;
                }
            }
        }
        at = next;
        level = 1;
    }
    return false;
}

// How much of the light from round about a face mirrors, over all the lobe of its roughness: x times its F0, y besides
// (Karis' fit of the split sum's table).
vec2 mirrors(float roughness, float NdotV) {
    vec4 r = roughness * vec4(-1.0, -0.0275, -0.572, 0.022) + vec4(1.0, 0.0425, 1.04, -0.04);
    float a = min(r.x * r.x, exp2(-9.28 * NdotV)) * r.x + r.y;
    return vec2(-1.04, 1.04) * a + r.zw;
}

vec3 blurredAt(int level, vec2 uv) {
    if (level <= 0) return textureLod(sceneColor, uv, 0.0).rgb;
    if (level == 1) return textureLod(blurred[0], uv, 0.0).rgb;
    if (level == 2) return textureLod(blurred[1], uv, 0.0).rgb;
    if (level == 3) return textureLod(blurred[2], uv, 0.0).rgb;
    if (level == 4) return textureLod(blurred[3], uv, 0.0).rgb;
    return textureLod(blurred[4], uv, 0.0).rgb;
}

// The picture round `uv`, `across` pixels wide.
vec3 pictureAt(vec2 uv, float across) {
    float steps = log2(max(across, 1.0));
    float level = min(steps < 2.0 ? steps * 0.5 : steps - 1.0, 5.0);
    int finer = int(level);
    float part = level - float(finer);
    vec3 color = blurredAt(finer, uv);
    return part > 0.01 ? mix(color, blurredAt(finer + 1, uv), part) : color;
}

// What the face shows of the picture round where its mirrored ray met it. A rough face spreads the ray into a lobe, wider
// the further it goes: as wide across as the face is foreshortened, and longer along the way the eye looks, so a sign is a
// streak down a wet road and a blot in a rough wall. Taken along its length by a few looks at the picture blurred to its width.
vec3 reflectedLobe(vec3 worldPos, vec3 N, vec3 R, float NdotV, float roughness, vec2 hitUV, vec3 hitPos) {
    float spread = 0.75 * roughness * roughness; // the lobe's slope: GGX's alpha, its tail left out
    float far = distance(worldPos, hitPos);
    float hitZ = max(-(matrices.view * vec4(hitPos, 1.0)).z, 0.05);
    float perMetre = 0.5 * params.resolution.y * matrices.projection[1][1] / hitZ;
    float across = 2.0 * spread * far * max(NdotV, 0.1) * perMetre;
    // Its length on the screen: the ray leaned towards the normal by the lobe's slope, the other way no further than the face.
    float lean = spread * 1.5;
    vec4 leanedClip = matrices.PV * vec4(worldPos + normalize(R + N * lean) * far, 1.0);
    vec2 leaned = leanedClip.xy / max(leanedClip.w, 1e-4) * 0.5 + 0.5;
    if (leanedClip.w <= 1e-4 || any(lessThan(leaned, vec2(0.0))) || any(greaterThan(leaned, vec2(1.0)))) {
        return pictureAt(hitUV, across);
    }
    vec2 way = leaned - hitUV;
    float along = length(way * params.resolution);
    if (along < 1.5 * max(across, 1.0)) {
        return pictureAt(hitUV, max(across, along));
    }
    const int kEachWay = 4;
    float below = min(1.0, dot(R, N) / max(lean, 1e-4));
    across = max(across, along / float(kEachWay));
    vec3 sum = vec3(0.0);
    float weights = 0.0;
    for (int i = -kEachWay; i <= kEachWay; ++i) {
        float at = float(i) / float(kEachWay);
        vec2 uv = hitUV + way * at;
        if (at < -below || any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
            continue;
        }
        float weight = exp(-3.0 * at * at);
        sum += pictureAt(uv, across) * weight;
        weights += weight;
    }
    return sum / max(weights, 1e-4);
}

void main() {
    const vec2 TexCoords = (floor(gl_FragCoord.xy) * params.stride + 0.5)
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
    // seen edge on, a lock was a mirror of the road behind it. An eye mirrors the lids round it (kSfeShadeEye).
    if (sfeIsFur(pbr) || sfeShading(pbr) == kSfeShadeEye) {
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
    // A coat mirrors over what is under it, by a roughness of its own (deferred_shading.fs).
    float coat = sfeClearcoat(pbr);
    roughness = mix(roughness, max(pbr.w, 0.08), coat);
    F0 = mix(F0, vec3(0.04), coat);
    // Worth a march by how much of a clear picture it would show; from there it comes in over as much again.
    vec3 F = fresnelSchlick(NdotV, F0);
    float gloss = 1.0 - roughness;
    float clear = max(F.r, max(F.g, F.b)) * gloss * gloss;
    if (clear < params.faintest) {
        FragColor = vec4(0.0);
        return;
    }
    vec2 split = mirrors(roughness, NdotV);
    // What mirrors nothing head on (F0 near nought) mirrors nothing at a slant either.
    vec3 specW = F0 * split.x + split.y * clamp(50.0 * max(F0.r, max(F0.g, F0.b)), 0.0, 1.0);

    float maxDist = max(params.maxDistance, 1.0);
    // Off the surface by a hair, more the further it is: the depth it stands on is no finer.
    vec2 hitUV;
    if (!march(worldPos + N * 0.0005 * distance(params.viewPos, worldPos), R, maxDist, hitUV)) {
        FragColor = vec4(0.0);
        return;
    }
    vec3 hitPos = sfeScenePosition(sceneDepth, hitUV, matrices.invProjection, matrices.invView);

    vec3 reflected = reflectedLobe(worldPos, N, R, NdotV, roughness, hitUV, hitPos);
    float travel = clamp(distance(worldPos, hitPos) / maxDist, 0.0, 1.0);
    // How far it is taken for what is there: less at the picture's edges, far off, where it is hardly worth it, and as rough
    // as the march ends at.
    float known = screenFade(hitUV) * (1.0 - travel * travel) * smoothstep(params.faintest, 2.0 * params.faintest, clear)
        * (1.0 - smoothstep(0.6, 0.72, roughness));
    // For ssr_apply.fs, blended as the picture times one less the alpha, plus the colour: the environment the lighting
    // mirrored here, a share of the picture it left in its alpha, gives way to what the ray met.
    FragColor = vec4(reflected * clamp(specW, 0.0, 1.0) * known, clamp(texture(sceneColor, TexCoords).a, 0.0, 1.0) * known);
}
