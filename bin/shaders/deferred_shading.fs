#version 450 core
#include "sfe.glsl"
#include "sfe_deferred_block.glsl"
#include "sfe_lod.glsl"

layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 4)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2D gAlbedoSpec;
layout(SFE_SET(0, 3)) uniform sampler2D ssao;
layout(SFE_SET(0, 5)) uniform sampler2D gOutlines;

layout(SFE_SET(0, 7)) uniform sampler2DArrayShadow PointLightShadowMapArray;
layout(SFE_SET(0, 8)) uniform sampler2DArrayShadow shadowMap;
layout(SFE_SET(0, 9)) uniform sampler2D gVelocity; // b: what a material's occlusion map shuts out (sfeGBufferVelocity)
layout(SFE_SET(0, 23)) uniform sampler2D gEmissive; // the light surfaces give off themselves (sfeGBufferEmissive)
layout(SFE_SET(0, 12)) uniform samplerCube irradianceMap;
layout(SFE_SET(0, 13)) uniform samplerCube prefilterMap;
layout(SFE_SET(0, 14)) uniform sampler2D brdfLUT;
// The sun's shadow over what is drawn, 0 lit and 1 in shadow (SunShadowPass, sun_shadow.fs): looked up there with its
// disk turned a sixteenth each over a 4x4 block and averaged back over the block, so it leaves no grain; a texel for
// every pixel up to 2160 lines, every second each way from there (sfeFullSizePixels), brought back by `upsampled`.
layout(SFE_SET(0, 10)) uniform sampler2D sunShadowMask;
// The rays of what stands over the scene out of every second pixel each way (SkyCoverRaysPass, sky_cover_rays.fs): each
// ray's openness in 6 bits, five rays to a word, for skyCoverLeft to weigh.
layout(SFE_SET(0, 22)) uniform usampler2D skyCoverRays;
// And the share the pixels that walked their own rays found (SkyCoverRaysPass's own walk, sky_cover_walk.fs), -1 at the
// rest.
layout(SFE_SET(0, 24)) uniform sampler2D skyCoverOwn;


layout(SFE_SET(1, 15), std140) uniform PushConstants {
    SfeDeferredBlock pc;
};

// The share of the sky the enclosures round `at` leave (a shelter's roof and walls: RenderData::ambient), by the rule
// AmbientVolumes::transmission keeps for the eye's (SkyCoverPass::kEye).
float enclosuresOpen(vec3 at) {
    float open = 1.0;
    for (int i = 0; i < int(pc.volumeCount); ++i) {
        vec4 p = pc.volumes[i].toLocal * vec4(at, 1.0);
        vec2 fade = pc.volumes[i].attenuation.xy;
        float width = max(fade.y, 1e-5);
        float depth = width;
        for (int j = 0; j < 6; ++j) {
            depth = min(depth, dot(pc.volumes[i].planes[j], p));
        }
        open = min(open, mix(1.0, fade.x, smoothstep(0.0, width, depth)));
    }
    return open;
}

#include "sfe_sky_cover.glsl"




layout(SFE_SET(1, 10), std140) uniform pointLightsBlock {
    SfePointLight pointLight[kSfePointLights];
} plb;




layout(SFE_SET(1, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

layout(SFE_SET(1, 3), std140) uniform PointLightMatrices {
    mat4 pointLightMatrices[72];
};

// The sun's shadow (sfe_sun_shadow.glsl), on these bindings.
#define SFE_SUN_SHADOW_DEPTH SFE_SET(0, 6)
#define SFE_SUN_SHADOW_BLOCK SFE_SET(1, 9)
#define SFE_SUN_SHADOW_MATRICES SFE_SET(1, 11)
#include "sfe_sun_shadow.glsl"

float TechniqueVogelPoint(SfePointLight light, int layer, vec3 projCoords) {
    float shadow = 0.0;

    const int sampleCount = clamp(light.samples, 1, 64);
    const float invSamples = 1.0 / float(sampleCount);
    const float angle = sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u) * 6.28318530718;

    for (int i = 0; i < sampleCount; i++) {
        const vec2 offset = vogel_disk_sample(uint(i), sampleCount, angle) * light.texelSize;
        // The map's one level asked for by no gradients: with the pixel's own, Direct3D 11's compiler can only take the
        // lamps' loop unrolled, all of what a lamp does in it twelve times over (40 s, and then none, X3511).
        const float lit = textureGrad(PointLightShadowMapArray, vec4(projCoords.xy + offset, layer + light.offset, projCoords.z), vec2(0.0), vec2(0.0));
        shadow += 1.0 - lit;
    }

    return shadow * invSamples;
}



// `sunk`: metres towards the light it is looked up besides, for a side turned from the light that is lit from under
// (sfeFromUnder): past the body it is the side of, which the map has, so only what else stands before the light shades it.
float PointLightCalculation(SfePointLight light, vec3 fragPosWorldSpace, vec3 Normal, float sunk) {//return 0.0 - light, 1.0 - dark
    const vec3 lightDir = normalize(light.Position - fragPosWorldSpace);
    const float facing = dot(Normal, lightDir);
    const float nDotL = clamp(facing, 0.0, 1.0);
    // texelSize is the PCF kernel, not 1/mapSize.
    const float mapTexel = 1.0 / 1024.0;
    // The light's bias as texels of its map, held between a little over half and one and a half; more the more the light
    // grazes.
    const float biasTexels = clamp(light.bias / mapTexel, 0.6, 1.5) * mix(2.0, 0.35, nDotL);
    // Looked up from a little off the surface, along its normal, by about the filter's width there (the faces' texels
    // widen with the distance): ground the light grazes shaded itself, darker under the cube's side faces than under
    // the one straight below, with an edge between.
    const float reach = length(light.Position - fragPosWorldSpace);
    // And towards the light by the bias, in the metres a texel is there (two a metre of the way, across a face's 90
    // degrees). Taken off the map's depth, as it was, it was a share of a depth that crowds towards the near plane: the
    // metres it stood for grew with the square of the way, some thirty centimetres to a metre ten metres from a lamp, and
    // whatever is smaller than that -- a bottle, a foot, a fence's rail -- cast no shadow there, or one apart from it.
    const vec3 receiver = fragPosWorldSpace + (Normal * (light.texelSize.x + mapTexel) * sqrt(max(1.0 - facing * facing, 0.0))
        + lightDir * mapTexel * biasTexels) * 2.0 * reach + lightDir * sunk;

    int layer = 0;
    vec3 projCoords = vec3(0.0);
    for (; layer < light.Layers; ++layer) {
        vec4 fragPosLightSpace = pointLightMatrices[layer + light.offset] * vec4(receiver, 1.0);
        projCoords = fragPosLightSpace.xyz / fragPosLightSpace.w;
        projCoords = projCoords * 0.5 + 0.5;
        if (projCoords.x > 0.0 && projCoords.x < 1.0 && projCoords.y > 0.0 && projCoords.y < 1.0 &&
            projCoords.z > 0.0 && projCoords.z < 1.0) {
            break;
        }
    }

    if (layer >= light.Layers) {
        return 0.0;
    }

    return TechniqueVogelPoint(light, layer, projCoords);
}

#include "sfe_surface_plane.glsl"
#include "sfe_pbr.glsl"
#include "sfe_environment_room.glsl"

// What `source` worked out a texel for every `stride`-th pixel each way says at this pixel (the AO, ssao.fs: every second
// up to 2160 lines, every fourth from there; the sun's shadow, sun_shadow.fs: every pixel, every second from there), this
// pixel's surface `z` metres from the eye along the view, a thin sheet or not: from the (up to) four texels round it, each by
// how near it is (bilinear) and as far as it lies on this pixel's own surface, by the distance and the thinness block_blur.cs
// wrote with each: by plain bilinear weights a texel past an edge lent the ground behind a thing its shade, or the thing
// the ground's light, in a rim round it. Where none of the four lies on it (a blade, a twig thinner than a texel), those of
// the sixteen round that do; where none of those either, the one of the four nearest it in depth.
// (Read from the full-size depth and material at each texel instead, the bog's lighting at 4K was 0.08 ms the longer.)
// `bySurface` (the sun's shadow; the AO runs on over a crease as it is): where the four differ (a shadow's edge, a
// crease) each counts only as far as its pixel lies on this one's surface by the angle and the drawn normal too
// (sfeOnSurface, sfeFacesAlike): by depth alone a lit wall lent the shadowed floor at its foot its light. Read off the
// full-size depth there alone: the four are within a tenth of each other over nearly all of a picture.
vec4 pixelPlace(ivec2 at) {
    const ivec2 size = textureSize(sceneDepth, 0);
    bool sky;
    const vec3 place = sfeSceneViewPosition(sceneDepth, (vec2(clamp(at, ivec2(0), size - 1)) + 0.5) / vec2(size), matrices.invProjection, sky);
    return vec4(place, sky ? -1.0 : 1.0);
}
vec3 pixelNormal(ivec2 at) {
    const vec3 normal = texelFetch(gNormal, min(at, textureSize(gNormal, 0) - 1), 0).rgb;
    return normal * inversesqrt(max(dot(normal, normal), 1e-10));
}
float onPixelSurface(ivec2 at, vec3 here, vec3 facing, vec3 normal, float tolerance, float eye) {
    const vec4 there = pixelPlace(at);
    return there.w < -0.5 ? 0.0 : sfeOnSurface(there.xyz - here, facing, tolerance, eye) * sfeFacesAlike(normal, pixelNormal(at));
}
float upsampled(sampler2D source, int stride, float z, bool thin, const bool bySurface) {
    ivec2 f = ivec2(gl_FragCoord.xy);
    if (stride == 1) {
        return texelFetch(source, f, 0).r;
    }
    ivec2 size = textureSize(source, 0);
    ivec2 most = size - 1;
    ivec2 i0 = f / stride;
    ivec2 rest = f - i0 * stride;
    vec2 along = vec2(rest) / float(stride);
    ivec2 odd = min(rest, ivec2(1));
    float tolerance = 0.02 * z + 0.02;
    vec2 texelSize = 1.0 / vec2(size);
    // The four texels from i0, values and depths, by two gathers where all four lie inside (in textureGather's order:
    // (0,1) (1,1) (1,0) (0,0)), by four fetches clamped to the far edges where not. Fetched one by one everywhere, the
    // lighting at 4K was 0.15-0.23 ms the longer.
    vec4 rs;
    vec4 gs;
    if (all(lessThan(i0, most))) {
        vec2 corner = (vec2(i0) + 1.0) * texelSize;
        rs = textureGather(source, corner, 0);
        gs = textureGather(source, corner, 1);
    }
    else {
        vec2 t00 = texelFetch(source, min(i0, most), 0).rg;
        vec2 t10 = texelFetch(source, min(i0 + ivec2(1, 0), most), 0).rg;
        vec2 t01 = texelFetch(source, min(i0 + ivec2(0, 1), most), 0).rg;
        vec2 t11 = texelFetch(source, min(i0 + ivec2(1, 1), most), 0).rg;
        rs = vec4(t01.x, t11.x, t10.x, t00.x);
        gs = vec4(t01.y, t11.y, t10.y, t00.y);
    }
    // Each texel's value taken as how far it is off the first's: where all four are alike, that value exactly, so a
    // shadow whole over a pixel is 1.0 there and what the lighting leaves out under it stays out (sfeReliefShade).
    const float nearest0 = rs.w;
    float nearest = nearest0;
    float nearestDz = 1e30;
    float sum = 0.0;
    float wsum = 0.0;
    float matched = 0.0;
    // (0,0) (1,0) (0,1) (1,1), each only where the pixel is past i0 that way (`odd`).
    const ivec2 at[4] = ivec2[](ivec2(0, 0), ivec2(1, 0), ivec2(0, 1), ivec2(1, 1));
    const float r4[4] = float[](rs.w, rs.z, rs.x, rs.y);
    const float g4[4] = float[](gs.w, gs.z, gs.x, gs.y);
    const vec4 span = abs(rs - nearest0);
    const bool differ = bySurface && !thin && max(max(span.x, span.y), max(span.z, span.w)) > 0.1;
    vec3 here = vec3(0.0);
    vec3 facing = vec3(0.0, 0.0, 1.0);
    vec3 normal = vec3(0.0);
    if (differ) {
        here = pixelPlace(f).xyz;
        facing = sfeSurfaceFacing(
            sfeSurfaceStep(here, pixelPlace(f + ivec2(1, 0)), pixelPlace(f + ivec2(2, 0)), pixelPlace(f - ivec2(1, 0)), pixelPlace(f - ivec2(2, 0))),
            sfeSurfaceStep(here, pixelPlace(f + ivec2(0, 1)), pixelPlace(f + ivec2(0, 2)), pixelPlace(f - ivec2(0, 1)), pixelPlace(f - ivec2(0, 2))));
        normal = pixelNormal(f);
    }
    for (int k = 0; k < 4; ++k) {
        ivec2 ij = at[k];
        if (ij.x > odd.x || ij.y > odd.y) {
            continue;
        }
        float tr = r4[k];
        float tg = g4[k];
        float dz = tg == 0.0 ? 1e30 : abs(abs(tg) - z);
        float near = (ij.x == 0 ? 1.0 - along.x : along.x) * (ij.y == 0 ? 1.0 - along.y : along.y);
        float onIt = exp(-(dz / tolerance) * (dz / tolerance));
        if (differ) {
            onIt *= onPixelSurface((i0 + ij) * stride, here, facing, normal, tolerance, z);
        }
        // Nor a blade's from the ground under it, or the ground's from the blade (block_blur.cs).
        float w = near * onIt * ((tg < 0.0) == thin ? 1.0 : 0.02);
        sum += (tr - nearest0) * w;
        wsum += w;
        matched += onIt * ((tg < 0.0) == thin ? 1.0 : 0.0);
        if (dz < nearestDz) {
            nearestDz = dz;
            nearest = tr;
        }
    }
    if (matched < 0.1) {
        // None of them lies on this pixel's surface (a blade, a twig thinner than a texel): those of the texels a step
        // further round that do, alike, as a thing beside it like it is lit and shut in as it is. The sixteen by four
        // gathers, each of the 2x2 round a corner, where all lie inside; by sixteen clamped fetches at the edges and where
        // the surface is told by more than the depth.
        float wideSum = 0.0;
        float wideW = 0.0;
        if (!differ && all(greaterThan(i0, ivec2(0))) && all(lessThan(i0 + 2, most + 1))) {
            for (int q = 0; q < 4; ++q) {
                vec2 corner = vec2(i0 + ivec2(q & 1, q >> 1) * 2) * texelSize;
                vec4 wr = textureGather(source, corner, 0);
                vec4 wg = textureGather(source, corner, 1);
                for (int c = 0; c < 4; ++c) {
                    float off = wg[c] == 0.0 || (wg[c] < 0.0) != thin ? 1e30 : abs(abs(wg[c]) - z) / tolerance;
                    float w = exp(-off * off);
                    wideSum += (wr[c] - nearest0) * w;
                    wideW += w;
                }
            }
        }
        else {
            for (int j = -1; j <= 2; ++j) {
                for (int i = -1; i <= 2; ++i) {
                    ivec2 place = clamp(i0 + ivec2(i, j), ivec2(0), most);
                    vec2 texel = texelFetch(source, place, 0).rg;
                    float off = texel.g == 0.0 || (texel.g < 0.0) != thin ? 1e30 : abs(abs(texel.g) - z) / tolerance;
                    float w = exp(-off * off);
                    if (differ && w > 1e-3) {
                        w *= onPixelSurface(place * stride, here, facing, normal, tolerance, z);
                    }
                    wideSum += (texel.r - nearest0) * w;
                    wideW += w;
                }
            }
        }
        if (wideW > 0.1) {
            return nearest0 + wideSum / wideW;
        }
    }
    return wsum > 1e-5 ? nearest0 + sum / wsum : nearest;
}

#include "sfe_sky_cover_rays.glsl"

// The share of the sky's light that what stands over this pixel's surface leaves it, facing `normal` (sfe_sky_cover.glsl),
// from the rays SkyCoverRaysPass walked: out of the (up to) four pixels round it that it walks from, weighed as
// sfe_sky_cover_rays.glsl weighs them, each ray by this pixel's own facing. So how a surface faces the sky is its own
// pixel's, and only where its rays start is off, by no more than a few tens of centimetres. A pixel none of them starts
// near enough to walked its own, and its share is there already.
float skyCoverLeft(vec3 normal) {
    const ivec2 pixel = ivec2(gl_FragCoord.xy);
    const float own = texelFetch(skyCoverOwn, pixel, 0).r;
    if (own >= 0.0) {
        return own;
    }
    ivec2 texels[4];
    float around[4];
    float near[4];
    sfeSkyCoverAround(pixel, texels, around, near);
    for (int k = 0; k < 4; ++k) {
        around[k] *= near[k];
    }
    const float aroundSum = around[0] + around[1] + around[2] + around[3];
    if (aroundSum <= 0.0) {
        // Never where the own walk did not run; all the sky rather than nothing.
        return 1.0;
    }
    uvec4 words[4];
    for (int k = 0; k < 4; ++k) {
        words[k] = texelFetch(skyCoverRays, texels[k], 0);
    }
    float open = 0.0;
    float weights = 0.0;
    for (uint ray = 0u; ray < SFE_SKY_COVER_RAYS; ++ray) {
        float found = 0.0;
        for (int k = 0; k < 4; ++k) {
            found += around[k] * sfeSkyCoverFromQuantum(words[k][ray / 5u] >> ((ray % 5u) * 6u));
        }
        const float w = sfeSkyCoverRayWeight(ray, normal.x, normal.y, normal.z);
        open += w * found;
        weights += w;
    }
    return open / (weights * aroundSum);
}

// What a surface is lit with, for the application to change (sfeUserLitSurface): the G-buffer's numbers, then what it may
// ask of the lighting besides, which comes as the engine lights by itself.
struct SfeLitSurface {
    vec3 albedo;     // linear
    float roughness; // 0.04 to 1
    float metallic;
    float specular;  // the specular factor, 1 a dielectric's 4%
    float coat;      // the clear coat, 0 none
    bool ground;     // the ground's material (sfeIsGround)
    bool eye;        // an eye (kSfeShadeEye)
    float reflects;  // the share of its reflectance (F0) it keeps, 1 all: in the lights' highlights and in the sky's
    float mirrors;   // the share it keeps of the sky's light it mirrors, 1 all; its coat's apart
    float eyeSun;    // an eye's: how bright the sun lies on it (sfeEyeMirrors), 0 not at all
    float eyeSky;    // and the open sky, times the sky overhead
    float eyeLamps;  // and a lamp, times its light there
    vec3 coatLight;  // light its coat mirrors besides the sky's, 0 none
    vec3 through;    // the colour of the light that comes through it from behind (MaterialComponent::translucency), its albedo unless said
    vec3 underTint;  // what a light that comes out from under it is multiplied by, over its albedo; 1 nothing
    vec3 underFades; // how fast each colour of the light through it dies as it gets thicker: the power its thinness (1 none, 0 as thick
                     // as its thickness map goes) is raised to; 1 all alike
    vec3 skyLight;   // what the sky's light on it, given back and mirrored, is multiplied by, 1 as it is: a place the sky is darker over
    float sheen;     // how much of the sheen it takes (a soft light and a rim, GraphicsSettings::sheenStrength), 0 none
};

// What an application changes in the light of what is drawn: what a surface is lit with, the sun's shadow on it, the
// air between the eye and it, and how an outline is drawn over it (sfe_user_lighting.glsl, the engine's defaults change
// nothing). Here, after every declaration above, so its functions may read them.
#include "sfe_user_lighting.glsl"

// What of a light from `L`, `light` of it falling on what faces it, comes out of a surface without having struck it there:
// the one sum for the sun, the directional lights and the lamps, each in its own shadow.
// - A sheet or a body of leaves (`translucency`, sfeThrough): lit from behind it glows in the colour of the light through it
//   (SfeLitSurface::through), most where the eye looks towards the light through it.
// - What scatters light under itself, skin (`under`, how much): the light goes round the edge it leaves the surface at, as far
//   as pc.sssWrap has it, and through the body where that is thin (`thinness`, 1 of no thickness to 0): an ear, a wing of the
//   nose, a finger, the redder the thicker it is, and nothing of a forearm. Let through whatever stood behind, the side
//   turned from the light glowed orange, brighter the further it was turned, a forearm like an ear.
vec3 sfeFromUnder(SfeLitSurface surface, vec3 N, vec3 V, vec3 L, vec3 light, float translucency, float under, float thinness) {
    const float facing = dot(N, L);
    vec3 from = vec3(0.0);
    if (translucency > 0.0) {
        const float intoLight = pow(max(dot(-V, L), 0.0), 6.0);
        from += surface.through * translucency * (max(-facing, 0.0) * kSfeThroughBehind + intoLight * kSfeThroughIntoSun) / 3.14159265;
    }
    if (under > 0.0) {
        const float wrap = max(pc.sssWrap, 0.0);
        const float round_ = clamp((facing + wrap) / max(1.0 + wrap, 1e-3), 0.0, 1.0) * 0.25;
        const float behind = max(-facing, 0.0) * pc.sssThrough / 3.14159265;
        from += surface.albedo * under * (surface.underTint * round_ + pow(vec3(max(thinness, 1e-4)), surface.underFades) * behind);
    }
    return from * light;
}
// Metres a body light comes through may be thick, about: how far towards a lamp a side turned from it is looked up in its
// shadow map (PointLightCalculation's `sunk`).
const float kSfeUnderThick = 0.03;

// A surface's own small relief's shade, read off what the screen holds round the pixel, so that every surface with a normal
// map has it, not only one whose height map is read (the ground's stones also cast theirs by it, gVelocity's a): from here a
// few steps towards the sun over the surface the depth gives (its plane without the normal maps), its height summed from the
// slopes its drawn normals have against that plane, and how far any of it stands over the ray from here. A step that lands on
// another surface ends it: the depth far from where the walk is, or what is drawn gone from the last step's by another way
// than the walk went, by more than a step's length -- over an edge onto what lies close behind it. Taken for this surface
// still, what lay there turned from the sun was summed as a rise of this one, and the web of a thumb stood in dark scraps
// along its edge before the finger behind it. Too short a walk on the screen is not made.
// A coarse mesh's smoothed normal leans off its triangle by itself, no relief in it (sfeGBufferVelocity's `lean`): summed as
// a slope it is a bulge that is not there, so at each step the most it can have made of the height is taken off, and
// what the drawn triangles themselves rise over the plane here, whose shade is the cast shadow's: without it
// a coarse mesh's triangles, a hand's above all, stood in the shade of their own smoothing, each to its edges -- dark
// squares on the skin that came and went as it turned in the sun.
// A step no longer on the screen than kSfeReliefStepPixels, and the walk shortened where kSfeReliefMostSteps of them do not
// reach as far: the slope is read at one pixel and stands for the step's whole stride, so a stone's rim a pixel or two wide
// read by steps 1.5 cm apart stood up as a wall 1.5 cm high, and every step that met a rim threw a sliver of shade of its
// own -- a comb behind each stone, its teeth a stride apart. Pixels of a screen 1080 lines high, whatever the frame's own
// (sfeLodPixelsPerUnit), as the levels of detail are picked: a surface's relief is its maps' texels, not the frame's
// pixels, and at 4K the walk took twice the steps for the same shade.
const int kSfeReliefSteps = 8;           // the fewest
const int kSfeReliefMostSteps = 32;
const float kSfeReliefStepPixels = 2.0;
const float kSfeReliefReach = 0.12;      // metres towards the sun at most
const float kSfeReliefSoft = 0.0025;      // metres over the ray at which the shade is whole
const float kSfeReliefLeastPixels = 4.0; // the walk's length on the screen under which it is not made

// Told in the view and turned to the world after: a kilometre out a world position's last digit is a fifth of a pixel near
// the eye, and the face came out leaning a way of its own at each.
vec3 sfeReliefBeside(vec3 seen, vec2 texel) {
    bool sky;
    const vec3 after = sfeSceneViewPosition(sceneDepth, TexCoords + texel, matrices.invProjection, sky) - seen;
    const vec3 before = seen - sfeSceneViewPosition(sceneDepth, TexCoords - texel, matrices.invProjection, sky);
    return mat3(matrices.invView) * (dot(after, after) <= dot(before, before) ? after : before);
}

float sfeReliefShade(vec3 P, vec3 L) {
    vec2 size = vec2(textureSize(sceneDepth, 0));
    // The face here, by the nearer of the two neighbours each way: across an edge the other lies on what is behind it.
    bool sky;
    const vec3 seen = sfeSceneViewPosition(sceneDepth, TexCoords, matrices.invProjection, sky);
    vec3 px = sfeReliefBeside(seen, vec2(1.0 / size.x, 0.0));
    vec3 py = sfeReliefBeside(seen, vec2(0.0, 1.0 / size.y));
    // No face where the two neighbours lie along one line with this point, told by the share of their lengths the cross
    // keeps: a fixed bound took every face within a metre or so of the eye, where a pixel spans a millimetre, for none.
    vec3 G = cross(px, py);
    if (dot(G, G) <= 1e-6 * dot(px, px) * dot(py, py)) {
        return 0.0;
    }
    G = normalize(G);
    if (dot(G, matrices.invView[3].xyz - P) < 0.0) {
        G = -G;
    }
    float lift = dot(L, G);
    vec3 T = L - G * lift;
    float along = length(T);
    if (lift <= 0.02 || along < 0.05) {
        return 0.0;
    }
    // Where the sun stands over the triangle here by no more than its smoothed normal leans off it, how high the sun is over
    // the surface is not known: the walk went along the triangle, any slope met was over it, and all of it was in shade.
    float lean = sfeLeanKept(texture(gVelocity, TexCoords).a);
    float sure = lean > 0.0 ? smoothstep(lean, 2.0 * lean, lift / along) : 1.0;
    if (sure <= 0.0) {
        return 0.0;
    }
    T /= along;
    float rise = lift / along;
    vec4 a = matrices.PV * vec4(P, 1.0);
    vec4 b = matrices.PV * vec4(P + T * kSfeReliefReach, 1.0);
    float pixels = length((b.xy / b.w - a.xy / a.w) * vec2(size.x / size.y, 1.0)) * sfeLodPixelsPerUnit(1.0);
    float shown = smoothstep(kSfeReliefLeastPixels, 2.0 * kSfeReliefLeastPixels, pixels);
    if (shown <= 0.0) {
        return 0.0;
    }
    int steps = int(clamp(ceil(pixels / kSfeReliefStepPixels), float(kSfeReliefSteps), float(kSfeReliefMostSteps)));
    float reach = kSfeReliefReach * min(1.0, float(steps) * kSfeReliefStepPixels / pixels);
    float stride = reach / float(steps);
    float height = 0.0;
    float bulge = 0.0; // the height the smoothing may have made up to here
    float most = -1.0;
    vec3 last = P;
    for (int s = 1; s <= steps; ++s) {
        vec3 Q = P + T * (stride * float(s));
        vec4 c = matrices.PV * vec4(Q, 1.0);
        vec2 uv = c.xy / c.w * 0.5 + 0.5;
        if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
            break;
        }
        vec3 there = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
        if (abs(dot(there - Q, G)) > 0.03 + stride) {
            break;
        }
        const vec3 off = there - last - T * stride;
        if (dot(off, off) > stride * stride) {
            break;
        }
        last = there;
        vec3 n = texture(gNormal, uv).xyz;
        float facing = dot(n, G) / max(length(n), 1e-4);
        if (facing < 0.25) {
            break;
        }
        height -= dot(normalize(n), T) / facing * stride;
        bulge += sfeLeanKept(texture(gVelocity, uv).a) * stride;
        most = max(most, height - rise * stride * float(s) - bulge - max(dot(there - P, G), 0.0));
    }
    return smoothstep(0.0, kSfeReliefSoft, most) * shown * sure;
}

// How far round what takes the sheen its soft light goes past the sun's edge (as SfeDeferredBlock::sssWrap has it for skin).
const float kSfeSheenWrap = 0.85;

// What an eye mirrors that is brighter than all round it (kSfeShadeEye): x the sun, 0 to 1, a disc of kSfeEyeSun radians
// round its middle, where the sun reaches the open kSfeEyeOut metres before the eye -- not by the shade of the lid and the
// brow, which lies on what is under the wet; y the open sky, 0 to 1: one small spot of it,
// kSfeEyeOpening radians round, as high as kSfeEyeOpeningUp, on the eye's side and towards the sun (kSfeEyeOpeningSunward),
// where the sky is brightest: the light in a drawn eye, by the pupil and at the same place in both. More of the sky lay on the
// iris as a bar or a window. The sky map alone has neither: its trees are near as bright as its sky, and more of it mirrored
// lay on the eye as an even milky film.
// Neither spot is an even round nor has an edge (sfeEyeSpot): drawn out kSfeEyeSpotLong times one way and as much narrower the other, tilted
// by kSfeEyeSpotTilt radians, its edge running a little. An even disc with an edge read as a dot stuck on the eye.
const float kSfeEyeOut = 0.06;
const float kSfeEyeSun = 0.22;
const float kSfeEyeLamp = 0.12; // and a lamp at least
// How much of a lamp's light gets to the eye's paint, past the wet and the lids round it: with all of it the white and the iris burnt out
// evenly, as paper, and nothing on them shone.
const float kSfeEyeUnder = 0.4;
const float kSfeEyeGlow = 0.1; // the glow of its coat round a lamp's spot, of what it is: whole, it was a grey smear over the pupil
const float kSfeEyeOpening = 0.17;
const float kSfeEyeOpeningUp = 0.35;
const float kSfeEyeOpeningSunward = 0.45;
const float kSfeEyeSpotLong = 1.22;
const float kSfeEyeSpotTilt = 0.5;
float sfeEyeSpot(vec3 way, vec3 to, float size) {
    if (dot(way, to) <= 0.0) {
        return 0.0;
    }
    const vec3 side = cross(vec3(0.0, 1.0, 0.0), to);
    const vec3 across = length(side) > 1e-3 ? normalize(side) : vec3(1.0, 0.0, 0.0);
    const vec3 off = way - to;
    const vec2 flat_ = vec2(dot(off, across), dot(off, cross(to, across)));
    const vec2 along = vec2(cos(kSfeEyeSpotTilt), sin(kSfeEyeSpotTilt));
    const vec2 at = vec2(dot(flat_, along) / kSfeEyeSpotLong, dot(flat_, vec2(-along.y, along.x)) * kSfeEyeSpotLong) / size;
    const float round_ = atan(at.y, at.x + 1e-6);
    const float far = length(at) / (1.0 + 0.06 * cos(2.0 * round_ + 0.9) + 0.04 * cos(3.0 * round_ + 2.2));
    // A bright middle and an edge that runs a little: squared twice, not a smear dying away from the very middle.
    return exp(-1.4 * far * far * far * far);
}
vec2 sfeEyeMirrors(vec3 at, vec3 normal, vec3 toEye, vec3 toSun) {
    const vec3 way = reflect(-toEye, normal);
    float sun = sfeEyeSpot(way, toSun, kSfeEyeSun);
    if (sun > 0.01) {
        const vec3 before = at + normal * kSfeEyeOut;
        float rim;
        const int layer = selectCascade(before, pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5), rim);
        const vec3 place = worldToShadowUv(layer, before);
        if (shadowUvOk(place) && place.z > textureLod(shadowMapDepth, vec3(place.xy, float(layer)), 0.0).r) {
            sun *= 1.0 - pc.shadowIntensity;
        }
    }
    const vec2 aside = toEye.xz / max(length(toEye.xz), 1e-3) + kSfeEyeOpeningSunward * toSun.xz / max(length(toSun.xz), 1e-3);
    const vec2 heading = aside / max(length(aside), 1e-3) * cos(kSfeEyeOpeningUp);
    return vec2(sun, sfeEyeSpot(way, vec3(heading.x, sin(kSfeEyeOpeningUp), heading.y), kSfeEyeOpening));
}

void main() {
    const vec3 FragPos = sfeScenePosition(sceneDepth, TexCoords, matrices.invProjection, matrices.invView);
    const vec4 normalSample = texture(gNormal, TexCoords);
    const vec3 nSample = normalSample.rgb;
    // Nothing drawn here (the sky, drawn by the background pass): black, as the end of the shader would have written it
    // after lighting it and filtering the shadow for nothing. The debug views still go through.
    if (dot(nSample, nSample) < 0.01 && pc.debugTerm < 0.5) {
        FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    const float nLen = length(nSample);
    const vec3 Normal = nLen > 1e-5 ? nSample / nLen : vec3(0.0, 1.0, 0.0);
    const float sssAmt = clamp((1.0 - nLen) * 2.0, 0.0, 1.0);
    const float Depth = normalSample.a;
    vec4 albedoSample = texture(gAlbedoSpec, TexCoords);
    vec3 albedo = albedoSample.rgb;
    float roughness = clamp(albedoSample.a, 0.04, 1.0);
    vec4 pbr = texture(gMaterial, TexCoords);
    float metallic = pbr.x;
    float specFactor = pbr.y;
    // How it is shaded (sfe.glsl, kSfeShade...): a coat only on the usual surface and an eye.
    const uint shading = sfeShading(pbr);
    const float glint = shading == kSfeShadeGlint ? sfeCoat(pbr) : 0.0;
    const bool ground = shading == kSfeShadeGround;
    float clearcoat = sfeClearcoat(pbr);
    // Hair mirrors the lights in a band across it, not as the surface it lies in would (kSfeShadeHair).
    const float hairSheen = shading == kSfeShadeHair ? sfeCoat(pbr) : 0.0;
    const vec3 hairWay = shading == kSfeShadeHair ? sfeHairWay(Normal, pbr.w) : vec3(0.0);
    // What lets the sun through (see sfeThrough).
    const bool letsThrough = (shading == kSfeShadeThin || shading == kSfeShadeLit) && clearcoat < 0.01;
    const float translucency = letsThrough && sssAmt <= 0.05 ? smoothstep(0.1, 1.0, pbr.w) : 0.0;
    // The application's say in what it is lit with, before anything below reads it (sfeUserLitSurface).
    SfeLitSurface surface;
    surface.albedo = albedo;
    surface.roughness = roughness;
    surface.metallic = metallic;
    surface.specular = specFactor;
    surface.coat = clearcoat;
    surface.ground = ground;
    surface.eye = shading == kSfeShadeEye;
    surface.reflects = 1.0;
    surface.mirrors = 1.0;
    surface.eyeSun = 0.0;
    surface.eyeSky = 0.0;
    surface.eyeLamps = 0.0;
    surface.coatLight = vec3(0.0);
    surface.underTint = vec3(1.0);
    surface.underFades = vec3(1.0);
    surface.through = albedo;
    surface.skyLight = vec3(1.0);
    surface.sheen = 0.0;
    sfeUserLitSurface(FragPos, surface);
    albedo = surface.albedo;
    roughness = clamp(surface.roughness, 0.04, 1.0);
    metallic = surface.metallic;
    specFactor = surface.specular;
    clearcoat = surface.coat;
    // What scatters light under it (skin), how much, and how thin the body is there (sfeFromUnder).
    const float under = sssAmt > 0.05 && metallic < 0.25 && clearcoat < 0.5 ? sssAmt * max(pc.sssStrength, 0.0) : 0.0;
    const float thinness = under > 0.0 && letsThrough ? clamp((pbr.w - 0.04) / 0.96, 0.0, 1.0) : 0.0;
    float ccRough = max(pbr.w, 0.04);
    // What the coat mirrors of a light, the sun or a lamp: a dielectric's 4%, as smooth as the coat is.
    const vec3 coatMirrors = vec3(0.04);
    const float coatRough = max(ccRough, 0.08);
    // How far this pixel's surface is from the eye along the view, and whether it is a thin sheet: what the AO and the sun's
    // shadow are brought back to it by.
    bool viewSky;
    const float viewZ = -sfeSceneViewPosition(sceneDepth, TexCoords, matrices.invProjection, viewSky).z;
    const bool thinHere = sfeIsThin(pbr);
    const float AmbientOcclusion = upsampled(ssao, int(sfeHalfSizePixels(float(textureSize(sceneDepth, 0).y))), viewZ, thinHere, false);
    // The material's own occlusion map: it darkens the sky's light and the reflections, never the sun or the lamps.
    const float materialAO = 1.0 - texture(gVelocity, TexCoords).b;

    const vec3 V = normalize(pc.viewPos - FragPos);
    const vec3 F0 = mix(vec3(0.04 * specFactor), albedo, metallic) * surface.reflects;
    const float f90 = clamp(50.0 * mix(0.04 * specFactor, 1.0, metallic), 0.0, 1.0);

    vec3 Lsun = normalize(-cascadedShadow.direction_intensity.xyz);
    const vec3 sunColour = cascadedShadow.color_and_misc.xyz;
    vec3 Lo = cookTorrance(
        Normal, V, Lsun,
        albedo, F0, roughness, metallic,
        sunColour * PI, f90);
    if (hairSheen > 0.0) {
        Lo += hairSheen * sunColour * PI * sfeHairSheen(hairWay, V, Lsun, albedo, roughness) * smoothstep(-0.2, 0.5, dot(Normal, Lsun));
    }
    // A glint mirrors the sun whole, over a spot a few pixels across (a sharper one falls between pixels and TAA takes
    // it for a firefly); the glare in bloom_extract.fs turns it into a star.
    vec3 flash = vec3(0.0);
    if (glint > 0.0) {
        flash = glint * cookTorrance(Normal, V, Lsun, vec3(0.0), vec3(1.0), 0.3, 0.0, sunColour * PI, 1.0);
    }

    // What comes from under the surface and through it, in shadow like the rest of the direct light. The shadow there is only
    // of what else stands before the sun (sfe_sun_shadow.glsl's sampleCascade), never of the skin's own turned side.
    Lo += sfeFromUnder(surface, Normal, V, Lsun, sunColour * PI, translucency, under, thinness);

    // Everywhere, turned from the sun or not: what wraps on past where the sun leaves a surface (the light under the
    // skin, the sheen) is shadowed there as on the side facing it. Read only where the surface faced the sun, the
    // shadow ended at that edge and the wrapped light came on there at once: a hard, ragged line down a face.
    // The application's say past where the cascades reach (sfeUserSunShadow).
    const float shadow = sfeUserSunShadow(FragPos, Normal,
        upsampled(sunShadowMask, int(sfeFullSizePixels(float(textureSize(sceneDepth, 0).y))), viewZ, thinHere, true));

    // A point light (a fire, a lantern) is its own: its shadow darkens only its light, never the sun's or the sky's,
    // and the sun's shadow leaves it alone. It dies away before its radius rather than ending there in a ring.
    vec3 Lpoint = vec3(0.0);
    // The directional lights past the key one (a moon at dusk beside the setting sun): along Direction from afar, in no
    // shadow of their own -- the cascades are the key light's. A loop of their own: in the lamps' one, which reads their
    // shadows, Direct3D 11's compiler could no longer unroll it. There they are passed over by their radius of next to
    // nothing (LightingPass).
    for (int idx = 0; idx < pc.pointLightsSize; idx++) {
        const SfePointLight light = plb.pointLight[idx];
        const vec3 Ld = -light.Direction;
        if (light.Type == 2) {
            Lpoint += sfeFromUnder(surface, Normal, V, Ld, light.Color * PI, translucency, under, thinness);
        }
        if (light.Type == 2 && dot(Normal, Ld) > 0.001) {
            Lpoint += cookTorrance(Normal, V, Ld, albedo, F0, roughness, metallic, light.Color * PI, f90);
            if (clearcoat > 0.01) {
                Lpoint += clearcoat * cookTorrance(Normal, V, Ld, vec3(0.0), coatMirrors, coatRough, 0.0, light.Color * PI, 1.0);
            }
            if (hairSheen > 0.0) {
                Lpoint += hairSheen * light.Color * PI * sfeHairSheen(hairWay, V, Ld, albedo, roughness) * dot(Normal, Ld);
            }
        }
    }
    for (int idx = 0; idx < pc.pointLightsSize; idx++) {
        const SfePointLight light = plb.pointLight[idx];
        // Its reach and a spot's cone as everything lit by it has them (sfePointLightReach).
        vec3 Lp;
        const float reach = sfePointLightReach(light, FragPos, Lp);
        if (reach <= 0.0) {
            continue;
        }
        const float facing = dot(Normal, Lp);
        const vec3 fromUnder = sfeFromUnder(surface, Normal, V, Lp, light.Color * reach, translucency, under, thinness);
        if (facing <= 0.001 && max(fromUnder.r, max(fromUnder.g, fromUnder.b)) < 1e-5) {
            continue;
        }
        // A sheet's shadow is looked up off its side towards the light, whichever way its one normal faces.
        const float lit = 1.0 - PointLightCalculation(light, FragPos, translucency > 0.0 && facing < 0.0 ? -Normal : Normal,
            under > 0.0 ? kSfeUnderThick * smoothstep(0.1, -0.1, facing) : 0.0);
        Lpoint += lit * fromUnder;
        if (facing <= 0.001) {
            continue;
        }
        const float size = light.size / max(distance(light.Position, FragPos), 1e-3);
        Lpoint += lit * cookTorranceBall(Normal, V, Lp, albedo * (surface.eye ? kSfeEyeUnder : 1.0), F0, roughness, metallic, light.Color * reach, f90, size);
        if (surface.eye) {
            // As it mirrors the sun: a spot with an edge.
            Lpoint += lit * clearcoat * light.Color * reach * surface.eyeLamps * sfeEyeSpot(reflect(-V, Normal), Lp, max(size, kSfeEyeLamp));
        }
        if (clearcoat > 0.01) {
            Lpoint += lit * clearcoat * (surface.eye ? kSfeEyeGlow : 1.0) * cookTorranceBall(Normal, V, Lp, vec3(0.0), coatMirrors, coatRough, 0.0, light.Color * reach, 1.0, size);
        }
        if (hairSheen > 0.0) {
            Lpoint += lit * hairSheen * light.Color * reach * sfeHairSheen(hairWay, V, Lp, albedo, roughness) * dot(Normal, Lp);
        }
    }

    Lo += flash;

    // A surface's own relief shades it too, as a cast shadow does: what its height map says where it worked that out (a
    // ground's stones: gVelocity's a over 1, sfeGBufferVelocity's `selfShade`), else what its normals round it say
    // (sfeReliefShade). Not both: off steep stones' normals the walk lands a step past their rims and drew a second shade,
    // apart from them, beside the height's. Not a leaf's: light goes through it. Nor where the cast shadow is whole
    // already, which it cannot deepen: under trees at 4K the walk there was a third of the lighting's time.
    const float givenShade = texture(gVelocity, TexCoords).a;
    const float reliefShade = translucency > 0.0 || shadow >= 1.0 ? 0.0 : givenShade >= 1.0 ? givenShade - 1.0 : sfeReliefShade(FragPos, Lsun);
    const float shadowFactor = 1.0 - pc.shadowIntensity * max(shadow, reliefShade);
    Lo *= shadowFactor;
    // A crease or the ground under a tent darker in the sun too, by a share of the AO (GraphicsSettings::ssaoSun), as
    // painted. The lamps keep theirs.
    Lo *= mix(1.0, mix(1.0, AmbientOcclusion, pc.ssaoAmount), pc.ssaoSun);
    Lo += Lpoint;
    // A side turned away from the sun is as much out of it as one under a cast shadow: the ambient and sheen below
    // dim alike, or the back of a trunk stays brighter than the ground in its shadow. Not where light comes through.
    const float sunVisible = sfeSunReaching(shadowFactor, translucency > 0.0 ? 1.0 : dot(Normal, Lsun), pc.shadowIntensity);

    vec3 F = fresnelSchlickRoughness(max(dot(Normal, V), 0.0), F0, roughness);
    vec3 kD = (1.0 - F) * (1.0 - metallic);
    vec3 irradiance = texture(irradianceMap, Normal).rgb * pc.iblStrength;
    vec3 diffuse = irradiance * albedo;
    vec3 R = sfeRoomed(matrices.roomEye, matrices.roomLow, matrices.roomHigh, FragPos, reflect(-V, Normal));
    vec3 prefilteredColor = textureLod(prefilterMap, R, roughness * MAX_REFLECTION_LOD).rgb * pc.iblStrength;
    vec2 brdf = texture(brdfLUT, vec2(max(dot(Normal, V), 0.0), roughness)).rg;
    vec3 specular = prefilteredColor * (F * brdf.x + brdf.y);
    specular *= surface.mirrors;
    specular *= 1.0 - clearcoat;
    // Hair mirrors the sky as far as it does the lights: a lock seen along itself would be grey with it, and one down
    // among the others sees none.
    specular *= shading == kSfeShadeHair ? hairSheen : 1.0;
    if (clearcoat > 0.01) {
        vec3 sunCol = sunColour * PI;
        vec3 Fc = fresnelSchlickRoughness(max(dot(Normal, V), 0.0), coatMirrors, ccRough);
        Lo += cookTorrance(Normal, V, Lsun, vec3(0.0), coatMirrors, coatRough, 0.0, sunCol, 1.0) * clearcoat;
        vec3 preCc = textureLod(prefilterMap, R, coatRough * MAX_REFLECTION_LOD).rgb * pc.iblStrength;
        vec2 brdfCc = texture(brdfLUT, vec2(max(dot(Normal, V), 0.0), coatRough)).rg;
        specular += preCc * (Fc * brdfCc.x + brdfCc.y) * clearcoat;
        specular += Fc * clearcoat * surface.coatLight;
        if (surface.eye) {
            const vec2 patches = sfeEyeMirrors(FragPos, Normal, V, Lsun) * clearcoat;
            Lo += sunColour * patches.x * surface.eyeSun;
            // So bright it is nearly white, as it burns out in an eye.
            const vec3 overhead = textureLod(prefilterMap, vec3(0.0, 1.0, 0.0), 0.5 * MAX_REFLECTION_LOD).rgb;
            specular += mix(overhead, vec3(sfeLuma(overhead)), 0.8) * pc.iblStrength * patches.y * surface.eyeSky;
        }
    }
    specular *= materialAO;
    float ao = mix(1.0, AmbientOcclusion, pc.ssaoAmount);
    ao = mix(ao, 1.0, clearcoat) * materialAO;
    vec3 ambient = kD * diffuse * ao + specular;
    ambient *= mix(pc.shadowAmbient, 1.0, sunVisible);
    // The share of the sky that reaches here, one for all that keeps it out (the surface's own, above, apart): the
    // enclosures round it -- tested a little off the surface, out along its normal: a tent's canvas from outside is
    // under the open sky, the same canvas from inside under the roof -- and what stands over it: a wood's crowns from
    // its floor and its trunks, a crown's outer leaves from its inner ones (SkyCoverPass, sfe_sky_cover.glsl; its rays
    // walked by SkyCoverRaysPass, weighed here), all the sky again towards the map's edge. The eye's exposure takes the
    // same two where it stands (SkyCoverPass::kEye).
    const float enclosed = enclosuresOpen(FragPos + Normal * 0.25);
    float skyLeft = 1.0;
    const vec2 onMap = (pc.skyCoverMatrix * vec4(FragPos, 1.0)).xy;
    const float edge = smoothstep(0.7, 0.95, max(abs(onMap.x), abs(onMap.y)));
    if (pc.skyCover.x > 0.0 && edge < 1.0) {
        skyLeft = mix(1.0, skyCoverLeft(Normal), pc.skyCover.x * (1.0 - edge));
    }
    const float skyVisible = enclosed * skyLeft;
    ambient *= skyVisible;
    // A metal does not gather light, it shows what is round it: in the shade or under a wood's crowns the world it
    // mirrors is still lit, so neither takes its reflection. Only an enclosure does.
    ambient += specular * metallic * enclosed * (1.0 - mix(pc.shadowAmbient, 1.0, sunVisible) * skyLeft);
    ambient *= surface.skyLight;
    // The environment's mirrored part of it, as it comes out: its share of the picture goes into the alpha (below).
    const vec3 mirroredSky = specular * surface.skyLight * mix(mix(pc.shadowAmbient, 1.0, sunVisible) * skyVisible, enclosed, metallic);

    // Backend-parity debugging: isolate one term so it can be captured and diffed on its own.
    // 1 shadow factor, 2 ambient/IBL, 3 direct light, 4 albedo, 5 normal, 6 AO (SSAO x material), 7 irradiance,
    // 8 prefiltered reflection, 9 brdf LUT, 15 the material's occlusion map alone, 16 the share of the sky that reaches it.
    if (pc.debugTerm > 0.5) {
        int term = int(pc.debugTerm + 0.5);
        vec3 dbg = vec3(0.0);
        if      (term == 1) dbg = vec3(shadowFactor);
        else if (term == 2) dbg = ambient;
        else if (term == 3) dbg = Lo;
        else if (term == 4) dbg = albedo;
        else if (term == 5) dbg = Normal * 0.5 + 0.5;
        else if (term == 6) dbg = vec3(ao);
        else if (term == 7) dbg = irradiance;
        else if (term == 8) dbg = prefilteredColor;
        else if (term == 9) dbg = vec3(brdf, 0.0);
        else if (term == 15) dbg = vec3(materialAO);
        else if (term == 16) dbg = vec3(skyVisible);
        else if (term == 14) {
            // R = hardware comparison sampler result, G = manual compare on the same texel,
            // B = stored depth. If R and G disagree the comparison sampler is the problem.
            int cc = pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5);
            float pickEdge = 1.0;
            int L = selectCascade(FragPos, cc, pickEdge);
            vec3 sp = worldToShadowUv(L, FragPos);
            float hw = texture(shadowMap, vec4(sp.xy, float(L), sp.z));
            float stored = texture(shadowMapDepth, vec3(sp.xy, float(L))).r;
            float manual = sp.z <= stored ? 1.0 : 0.0;
            dbg = vec3(hw, manual, stored);
        }
        else if (term == 13) {
            // The cross-fade weight itself: black = pure current cascade, white = fully the next
            // one. Shows exactly where the transition band sits on screen.
            int cc = pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5);
            float pickEdge = 1.0;
            int L = selectCascade(FragPos, cc, pickEdge);
            dbg = vec3(L + 1 < cc ? smoothstep(0.8, 1.0, pickEdge) : 0.0);
        }
        else if (term == 12) {
            // Receiver depth minus stored occluder depth, amplified. >0.5 means the receiver sits
            // behind an occluder and should be shadowed; 0.5 means nothing is stored above it.
            int cc = pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5);
            float pickEdge = 1.0;
            int L = selectCascade(FragPos, cc, pickEdge);
            vec3 sp = worldToShadowUv(L, FragPos);
            float blocker = texture(shadowMapDepth, vec3(sp.xy, float(L))).r;
            dbg = vec3((sp.z - blocker) * 100.0 + 0.5);
        }
        else if (term == 11) {
            // Green where the selected cascade's UV+depth are inside [0,1] (a shadow lookup can
            // happen at all), red where they are not and the test silently returns "lit".
            int cc = pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5);
            float pickEdge = 1.0;
            int L = selectCascade(FragPos, cc, pickEdge);
            vec3 sp = worldToShadowUv(L, FragPos);
            dbg = shadowUvOk(sp) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
        }
        else if (term == 10) {
            // Chosen cascade, as a step per level: 0 black, then 0.25 / 0.5 / 0.75 / 1.0.
            int cc = pc.cascadeCount > 0 ? pc.cascadeCount : int(cascadedShadow.color_and_misc.w + 0.5);
            float pickEdge = 1.0;
            int L = selectCascade(FragPos, cc, pickEdge);
            dbg = vec3(float(L + 1) / float(max(cc, 1)));
        }
        FragColor = vec4(dbg, 0.0);
        return;
    }

    vec3 lighting = ambient + Lo;

    // Sheen: a soft wrapped light and a rim on what the application says takes it (SfeLitSurface::sheen), by the sun's
    // colour held to a modest brightness.
    if (surface.sheen >= 0.02 && pc.sheenStrength >= 0.01) {
        vec3 sheenLight = sunColour;
        float peak = max(sheenLight.r, max(sheenLight.g, sheenLight.b));
        sheenLight *= peak > 1.0 ? 1.25 / peak : 1.0;
        float wrapL = clamp((dot(Normal, Lsun) + kSfeSheenWrap) / (1.0 + kSfeSheenWrap), 0.0, 1.0);
        float rim = pow(1.0 - max(dot(Normal, V), 0.0), 3.0) * pc.rimStrength;
        lighting += vec3(sfeLuma(albedo)) * sheenLight * (wrapL * 0.12 + rim * 0.04) * pc.sheenStrength * surface.sheen * sunVisible;
    }

    // What glows (a lamp's glass) gives off its own light over what falls on it, in no shadow. A fill of a surface's shade
    // (alpha 1, MaterialComponent::fillLight) is a painter's light in the shade rather than a glow: the sky's light lifted
    // there, so it goes as the sky's light goes. There only, giving way where the sun reaches; dimmed under a roof, under
    // what stands over it and in a crease (the AO); and as bright as the sky overhead is now against the sky it is given
    // for (pc.fillSky). So a drawn crown's shade is as cool as a painter makes it without bluing its sunlit tops (one fill
    // over both made them pale and kept the shade olive under a wood's crowns), and neither under a wood's crowns nor at
    // dusk or night does it glow: given whatever the sky, a crown's shade stayed pale green at midnight, the brightest
    // thing in a dark wood.
    const vec4 ownLight = texture(gEmissive, TexCoords);
    const float inShade = clamp((1.0 - sunVisible) / max(pc.shadowIntensity, 1e-3), 0.0, 1.0);
    const float skyNow = dot(texture(irradianceMap, vec3(0.0, 1.0, 0.0)).rgb * pc.iblStrength, vec3(0.2126, 0.7152, 0.0722));
    const float skyShare = pc.fillSky > 0.0 ? skyNow / pc.fillSky : 1.0;
    lighting += ownLight.rgb * mix(vec3(1.0), surface.skyLight * (skyVisible * inShade * ao * skyShare), ownLight.a);

    // The application's air between the eye and here (sfeUserAir).
    vec3 color = sfeUserAir(lighting, FragPos, V, Depth);
    if (dot(nSample, nSample) < 0.01) {
        FragColor = vec4(0.0, 0.0, 0.0, 1.0);
        return;
    }
    color = sfeUserOutlined(color, texture(gOutlines, TexCoords).b);
    // The alpha: how much of it is the environment mirrored, which a reflection found on the screen stands in for (ssr.fs).
    FragColor = vec4(color, clamp(sfeLuma(mirroredSky) / max(sfeLuma(color), 1e-6), 0.0, 1.0));
}
