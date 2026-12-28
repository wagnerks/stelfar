#ifndef SFE_SUN_SHADOW_GLSL
#define SFE_SUN_SHADOW_GLSL
#include "sfe_shared.glsl"
// The sun's shadow from its cascades: sun_shadow.fs for what is drawn (deferred_shading.fs reads it), water.fs for the
// water. The includer says where the three resources are bound, as SFE_SET(set, binding) of each: SFE_SUN_SHADOW_DEPTH
// (the cascades' depth), SFE_SUN_SHADOW_BLOCK (SfeSunShadow, LightingPass::fillCascadedShadows), SFE_SUN_SHADOW_MATRICES (the
// cascades' matrices).
// It may say too how the filter's disk is turned at this pixel, as SFE_SUN_SHADOW_TURN: x the turn, 0..1; y where
// in its ring each sample sits, 0..1. By default a noise that stands still, the rings' middles: water.fs. sun_shadow.fs
// gives each pixel of a 4x4 block a sixteenth of both (sfeBlockNoise), for its blur to put the sixteen back together.
// Shared with C++: renderModule/renderPasses/LightingPass.h is its home (renderModule/GpuShared.h).

struct SfeSunCascade {
    // x 1/resolution, y world size of one texel, z depth bias, w samples
    vec4 cascade;
    // x light-space depth extent of this cascade, y the sun's width (the penumbra's metres a metre from the caster),
    // z the widest penumbra, metres, w how far light spreads under the skin, metres
    vec4 cascadeExtra;
};

// The sun and its cascades (cascadedShadowBlock).
struct SfeSunShadow {
    vec4 direction_intensity; // xyz direction, w intensity
    vec4 color_and_misc;
    SfeSunCascade data[6];
    vec4 cascadeSplits;
    vec4 cascadeSplits2;
    vec4 firstWhole; // x the first cascade that holds every caster towards the sun (CsmFrame::firstWhole, cascadeShadow); yzw the eye
};

#ifndef SFE_SHARED_TYPES
#ifndef SFE_SUN_SHADOW_TURN
#define SFE_SUN_SHADOW_TURN vec2(sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u), 0.5)
#endif
// And, as SFE_SUN_SHADOW_HANDOVER, a value 0..1 at this pixel by which the ring where one cascade hands over to the next
// is shared out: where the handover has gone past it, the next cascade alone is looked up here, else this one alone, so
// a pattern of the two that a blur after puts back together (sun_shadow.fs, a sixteenth of a 4x4 block each). Not said,
// both are looked up and mixed at every pixel of the ring (water.fs).


layout(SFE_SUN_SHADOW_DEPTH) uniform sampler2DArray shadowMapDepth;

layout(SFE_SUN_SHADOW_BLOCK, std140) uniform cascadedShadowBlock {
    SfeSunShadow cascadedShadow;
};

layout(SFE_SUN_SHADOW_MATRICES, std140) uniform LightSpaceMatrices {
    mat4 lightSpaceMatrices[6];
};

vec2 vogel_disk_sample(uint sample_index, int sample_count, float angle, float ring) {
  const float golden_angle = 2.399963f; // radians
  float r                  = sqrt(sample_index + ring) / sqrt(sample_count);
  float theta              = sample_index * golden_angle + angle;
  float sine, cosine;

  sine = sin(theta);
  cosine = cos(theta);
  return vec2(cosine, sine) * r;
}

vec2 vogel_disk_sample(uint sample_index, int sample_count, float angle) {
  return vogel_disk_sample(sample_index, sample_count, angle, 0.5);
}

// Skin past the sun's edge is asked only what else stands before the sun (sampleCascade), and all the map has of itself there
// is its own far side, rising towards the sun beside the place looked up: so what is found is let be by as much as the skin
// may have risen on the way to it, kSkinRise metres a metre aside, the texel it is read by with it, kSkinRiseMost at the most.
// Over the place itself it has risen by next to nothing, and what stands there is another thing however near: let be by one
// measure all over, the lid over an eye, a centimetre off, cast no shadow on the one under it, which stood out red.
const float kSkinRise = 0.3;
const float kSkinRiseMost = 0.0025;

// Those metres for a sample `aside` metres from the place; `rise`: how much of it the place takes, 0 to 1.
float ownRise(float aside, float worldTexel, float rise) {
    return min((aside + worldTexel) * kSkinRise, kSkinRiseMost) * rise;
}

// The mean gap, metres along the light, between this point and what stands between it and the sun, -1 where nothing
// does. Of what lies within `searchUv` of it only what is far enough over it for its penumbra to reach this far
// sideways: round the foot of a trunk the trunk's top, a stride off across the map, made the shadow there as soft as
// its tip's. Of SFE_SUN_SHADOW_BLOCKER_SAMPLES samples, 16 unless the includer says (sun_shadow.fs, whose blur puts a
// 4x4 block's sixteen turns back together, 8). `gapFrom`: metres the point looked up from lies towards the sun of the
// point the shadow is for (sampleBeyond), 0 where it is that point. `rise`: as kSkinRise's.
#ifndef SFE_SUN_SHADOW_BLOCKER_SAMPLES
#define SFE_SUN_SHADOW_BLOCKER_SAMPLES 16
#endif
float blockerGap(int layer, vec3 proj, float searchUv, float uvTexel, float worldTexel, float depthRange,
                 float sunWidth, float angle, float ring, float gapFrom, float rise) {
    const int BLOCKER_SAMPLES = SFE_SUN_SHADOW_BLOCKER_SAMPLES;
    float sum = 0.0;
    int count = 0;
    for (int i = 0; i < BLOCKER_SAMPLES; ++i) {
        vec2 offset = vogel_disk_sample(uint(i), BLOCKER_SAMPLES, angle, ring) * searchUv;
        float depth = texture(shadowMapDepth, vec3(proj.xy + offset, float(layer))).r;
        // Metres aside, a texel and a half spared: what stands on the point itself always counts.
        float aside = length(offset) / uvTexel * worldTexel;
        float over = (proj.z - depth) * depthRange - ownRise(aside, worldTexel, rise);
        float gap = over + gapFrom;
        if (over > 0.5 * worldTexel && aside <= 0.5 * gap * sunWidth + 1.5 * worldTexel) {
            sum += gap;
            ++count;
        }
    }
    if (count == 0) {
        return -1.0;
    }
    return sum / float(count);
}

// The four texels round `uv`, each lit where what it stores is not nearer the sun than `depth`; bilinear between them,
// as the comparison sampler did.
float litAt(int layer, vec2 uv, float depth, float texels) {
    vec2 t = uv * texels - 0.5;
    vec2 base = floor(t);
    vec2 f = t - base;
    vec4 stored = textureGather(shadowMapDepth, vec3((base + 1.0) / texels, float(layer))); // (0,1) (1,1) (1,0) (0,0)
    vec4 lit = step(vec4(depth), stored);
    return mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
}

// The same four texels for a thin sheet among others like it (a leaf in a crown): lit by what is left of the sun past the metres the map keeps of what
// stands before it towards the sun, exp(-metres / through). A crown is clumps of cards crossed every way, each card in
// the map (holed by the thin light, sfeLightHole), so a leaf deep in its clump lies under the clump's own sunward cards.
// Shadowed or not by them, the cards cut sharp-edged shadows across each other: half a leaf lit and half not, a clump's
// core black, the crossing showing. As a body the sun fades from a clump's sunward side into it, and lit from behind a
// clump glows at its rim, where there is least of it between the leaf and the sun; what stands a metre and more over it
// shadows it as before.
float throughAt(int layer, vec2 uv, float depth, float texels, float depthRange, float through) {
    vec2 t = uv * texels - 0.5;
    vec2 base = floor(t);
    vec2 f = t - base;
    vec4 stored = textureGather(shadowMapDepth, vec3((base + 1.0) / texels, float(layer))); // (0,1) (1,1) (1,0) (0,0)
    vec4 lit = exp(-max(vec4(depth) - stored, vec4(0.0)) * depthRange / through);
    return mix(mix(lit.w, lit.z, f.x), mix(lit.x, lit.y, f.x), f.y);
}

// Metres of thin sheets over which the sun dies among them, for one of them (sampleCascade, throughAt); 0, it is
// shadowed or not as anything else is. The includer may say it as SFE_SUN_SHADOW_THIN_THROUGH (sun_shadow.fs, from SunShadowPass's
// settings); the water's own lookup (water.fs) has none.
#ifndef SFE_SUN_SHADOW_THIN_THROUGH
#define SFE_SUN_SHADOW_THIN_THROUGH 0.0
#endif

// The filter's least radius, texels: an edge sharper than the map can draw it showed the map's texels as stairs along
// it -- under a chin, over a shoulder. The includer may say it as SFE_SUN_SHADOW_LEAST_TEXELS (sun_shadow.fs, from
// SunShadowPass's settings: 1.5 left the stairs as teeth along a handle's shadow on a door).
#ifndef SFE_SUN_SHADOW_LEAST_TEXELS
#define SFE_SUN_SHADOW_LEAST_TEXELS 1.5
#endif

// `leastUv`: the filter's least radius (sampleCascade). `through`: a thin sheet's metres of others like it (throughAt), 0
// for anything else. `gapFrom`, `rise`: as blockerGap's.
float TechniqueVogelCascaded(int layer, float bias, vec3 projCoords, float leastUv, float through, float gapFrom, float rise) {
    if (projCoords.x < 0.0 || projCoords.x > 1.0 || projCoords.y < 0.0 || projCoords.y > 1.0 ||
        projCoords.z < 0.0 || projCoords.z > 1.0) {
        return 0.0;
    }

    vec2 turn = SFE_SUN_SHADOW_TURN;
    float angle = turn.x * 6.28318530718;
    float uvTexel = max(cascadedShadow.data[layer].cascade.x, 1.0 / 4096.0);
    projCoords.z -= bias;

    const int sampleCount = clamp(int(cascadedShadow.data[layer].cascade.w + 0.5), 4, 16);

    // Contact hardening: sharp where the shadow leaves what casts it, wider the further it falls from it, as the sun's
    // width (cascadeExtra.y, the penumbra's metres a metre from the caster) spreads it, up to the widest penumbra
    // (cascadeExtra.z, metres). It was held to ten texels: a few centimetres near the eye, so near shadows were all
    // sharp and the far ones soft only by their cascade's coarser texels.
    // Never sharper than leastUv.
    float worldTexel = max(cascadedShadow.data[layer].cascade.y, 1e-6);
    float depthRange = max(cascadedShadow.data[layer].cascadeExtra.x, 1e-4);
    float sunWidth = cascadedShadow.data[layer].cascadeExtra.y;
    float widestUv = max(0.5 * cascadedShadow.data[layer].cascadeExtra.z / worldTexel * uvTexel, leastUv);
    float radius = leastUv;
    float gap = blockerGap(layer, projCoords, widestUv, uvTexel, worldTexel, depthRange, sunWidth, angle, turn.y, gapFrom, rise);
    if (gap > 0.0) {
        radius = clamp(0.5 * gap * sunWidth / worldTexel * uvTexel, leastUv, widestUv);
    }
    float shadow = 0.0;
    int used = 0;
    for (uint i = 0; i < uint(sampleCount); ++i) {
        vec2 offset = vogel_disk_sample(i, sampleCount, angle, turn.y) * radius;
        vec2 uv = projCoords.xy + offset;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0) {
            continue;
        }
        float depth = projCoords.z - ownRise(length(offset) / uvTexel * worldTexel, worldTexel, rise) / depthRange;
        float lit = through > 0.0 ? throughAt(layer, uv, depth, 1.0 / uvTexel, depthRange, through)
                                  : litAt(layer, uv, depth, 1.0 / uvTexel);
        shadow += 1.0 - lit;
        used += 1;
    }
    if (used == 0) {
        return 0.0;
    }
    return shadow / float(used);
}

vec3 worldToShadowUv(int layer, vec3 worldPos) {
    vec4 light = lightSpaceMatrices[layer] * vec4(worldPos, 1.0);
    vec3 proj = light.xyz / light.w;
    proj.xy = proj.xy * 0.5 + 0.5;
    proj.z = proj.z * 0.5 + 0.5;
    return proj;
}

// How far a surface is looked up off itself along its normal, metres (sampleCascade): the most a side lit is, edge-on to the
// sun, and the least a side turned away is there.
const float kTurnedReachMost = 0.02;
// How far past the sun's edge (-N.L) a side trades a side lit's push out along its normal for a side turned away's, whole
// (sampleCascade). None of it before the edge: over the last of the light it went past what stood near, and a shadow on a
// glove ended in a bright ragged line short of where the light does. As far past it as a side turned away takes to be as
// dark as one under a cast shadow (sfe_pbr.glsl's sfeSunReaching): a shadow let go of sooner ended at the sun's edge
// against a side still half in the sky's light, a line torn along every bump of the normal map.
const float kTurnedOver = 0.35;
// Between which -N.L skin comes to be let past its own far side (kSkinRise), by how much it scatters (sampleCascade).
const float kSkinRiseFrom = -0.25;
const float kSkinRiseWhole = 0.05;
// The light (N.L) over which the contact shadow goes at the sun's edge.
const float kTerminatorBand = 0.1;
// Both for skin whole, before the edge, by how much it scatters: the light that wraps round past the sun's edge on it
// (deferred_shading.fs) is as wide, and a fold just turned to the sun, in the shadow of the one beside it, came out a dark
// scrap among skin turned from the sun and lit by that light: under the eyes, by the triangle.
const float kTerminatorBandSkin = 0.4;
float sfeTerminatorBand(float scatter) {
    return mix(kTerminatorBand, kTerminatorBandSkin, scatter);
}

// `card`: a blade or a leaf, drawn into the map from both sides.
float sampleCascade(int layer, vec3 worldPos, vec3 Normal, bool card, float scatter) {
    // Compared flat, with the point's own depth: of a closed shape the map keeps only the sides turned from the sun
    // (CascadedShadowPass culls those facing it), so a side being lit is never in it to shadow itself -- but for a
    // coarse mesh's triangle just turned from the sun while its smoothed normal still faces it, which the casters' slope
    // bias (GraphicsSettings::shadowSlopeBias) pushes off past the filter. The lookup is
    // left where it is but for a quarter texel along the normal, for a surface that bends within a texel; the residual
    // depth bias, a tenth of the authored texels (cascade.z), is what rounding leaves. A card is in the map itself: by
    // the authored texels whole. A plane drawn from each triangle's depth, as this compared with before, was that
    // triangle's alone: over the filter on a finger or a cheek it passed behind the far side, and the shadow there came
    // in facets, triangle by triangle.
    // A round thing turning from the sun (a head, an arm, a bottle) meets its own far side in the map within the
    // filter's reach of its outline, and shadowed itself in a band along the edge the light leaves. Looked up off
    // itself the more it is turned, by the filter's radius and the texel it reads round each sample, out past its own
    // outline. Never more than two centimetres, which nothing's shadow shows standing off its foot; a far cascade's
    // texels are decimetres.
    // Skin (`scatter`) is lit by the light that went in under it a few millimetres round, shadow and all: its filter
    // never narrower than that (cascadeExtra.w). A shadow's edge on it is as soft, and its texture as sharp as it was.
    // A side turned from the sun is what the map keeps (it draws the sides turned away), so compared with itself it came
    // out lit or shadowed by rounding, triangle by triangle. It is looked up from the open air before it, two centimetres out
    // along its normal at the least and never less than the filter's reach. A side lit goes over to it past the sun's edge
    // (kTurnedOver).
    // Skin is lit past the sun's edge too, by the light that wraps round under it (deferred_shading.fs), and that light dies
    // away by itself the further it is turned: what the map is asked there is only what else stands before the sun. So skin
    // is let past its own far side, which is all of itself the map has there (kSkinRise), and never past whatever stands off
    // it. Looked up from the open air as the rest is, the place came out past its
    // own outline here and short of it there, and past a thing held against it as well: a hand came out in red lit streaks
    // beside the dark of its own shadow, as if the sun came through what it held.
    // Turned by its smoothed normal, never by its triangle's own way: a coarse mesh (a face, a hand) has whole triangles
    // turned the other way than the smoothed normal over them. Taken by those, where a shadow falls across the sun's edge
    // (a brow's over the bridge of a nose at midday) some triangles stood in it and the next ones not, each to its edges.
    // SFE_SUN_SHADOW_TERMINATOR, 0 to 1, where the includer blurs what it reads: each pixel then looks up from one of the
    // two places, more of them from the second the nearer the sun's edge, and the shadow goes softly there; from a place
    // between the two it changed over at one line.
    float worldTexel = cascadedShadow.data[layer].cascade.y;
    float uvTexel = max(cascadedShadow.data[layer].cascade.x, 1.0 / 4096.0);
    float depthRange = max(cascadedShadow.data[layer].cascadeExtra.x, 1e-4);
    vec3 sunward = -normalize(cascadedShadow.direction_intensity.xyz);
    // A card is lit on whichever of its sides the sun is on, and its one normal may face either way (a leaf seen from
    // behind; a crown whose cards face every way). Looked up off the side away from the sun, the lookup went in past
    // the card's own place in the map and the card shadowed itself: half the leaves of such a crown, the crown dark in
    // full sun and lit by the sky alone, flat. So a card is looked up off its sunward side.
    if (card && dot(Normal, sunward) < 0.0) {
        Normal = -Normal;
    }
    float facing = -dot(Normal, sunward);
    float turned = sqrt(max(1.0 - facing * facing, 0.0));
    float least = max(float(SFE_SUN_SHADOW_LEAST_TEXELS) * worldTexel, scatter * cascadedShadow.data[layer].cascadeExtra.w);
    float reach = min(least + worldTexel, kTurnedReachMost);
    float off = 0.25 * worldTexel + reach * turned;
    float away = smoothstep(0.0, kTurnedOver, facing) * (1.0 - scatter);
    float air = 0.25 * worldTexel + max(least + worldTexel, kTurnedReachMost) * turned;
#ifdef SFE_SUN_SHADOW_TERMINATOR
    away = away > SFE_SUN_SHADOW_TERMINATOR ? 1.0 : 0.0;
#endif
    float rise = scatter * smoothstep(kSkinRiseFrom, kSkinRiseWhole, facing);
    vec3 at = worldPos + Normal * mix(off, air, away);
    vec3 proj = worldToShadowUv(layer, at);
    float bias = (card ? 1.0 : 0.1) * cascadedShadow.data[layer].cascade.z * worldTexel / depthRange;
    return TechniqueVogelCascaded(layer, bias, proj, least / worldTexel * uvTexel, card ? float(SFE_SUN_SHADOW_THIN_THROUGH) : 0.0, 0.0, rise);
}

bool shadowUvOk(vec3 proj) {
    return proj.x >= 0.0 && proj.x <= 1.0 && proj.y >= 0.0 && proj.y <= 1.0 && proj.z >= 0.0 && proj.z <= 1.0;
}

// From where on, as a share of the way from the eye to a cascade's end, its shadow is handed over to the next one's; and
// where the last one's fades out. The next map's texels are some four times as wide, its edges as much softer and what is
// small (a blade of grass) hardly in it, so the two never look the same: handed over in the outer fifth of the circle, a
// few rows of the picture for a cascade far out, the change stood as an arc on the grass, its shadows dense to one side and
// gone to the other. Over half the way it goes as slowly as things grow smaller with distance.
const float kHandoverFrom = 0.5;
const float kLastFadesFrom = 0.8;

// How far along the way from the eye to where cascade `i` ends the fragment lies, in its own direction: 0 at the eye, 1 at
// the end, more past it. A cascade ends at the rim of its circle, or at the map's near or far plane along the light. Each is
// fitted to a circle around its slice of the view (the first round the player's body when there is one,
// RenderData::shadowFocus) -- that is what holds the fit still while the camera turns -- and the square map only
// circumscribes it, so the circle is the region the cascade was built for. Choosing by distance along the view direction
// instead, as this did, cuts the ground into slabs across the view, and the step between cascades then runs as a
// straight band over the floor. A straight line is the one shape the eye finds in a scene that has none.
// The planes count as the rim does, and the shadow is handed over towards them alike: under a low sun the ground in a
// circle runs on past the far plane, and where that met the ground the sharp shadow turned to the next one's soft on
// just such a line.
// Told from the eye and not from the circle's middle, which lies ahead of it: by that the place at the eye's own feet was
// near the end as well. One whose circle the eye is not in (round the body, from behind it) has no such way: how far out
// from its middle, then, the outer fifth of it the way handed over in.
float cascadeShare(int i, vec3 worldPos) {
    vec3 at = worldToShadowUv(i, worldPos) * 2.0 - 1.0;
    vec3 eye = worldToShadowUv(i, cascadedShadow.firstWhole.yzw) * 2.0 - 1.0;
    float out2 = dot(eye.xy, eye.xy);
    if (out2 >= 0.98 || abs(eye.z) >= 0.99) {
        float edge = max(length(at.xy), abs(at.z));
        return edge < 1.0 ? mix(kHandoverFrom, 1.0, clamp((edge - 0.8) / 0.2, 0.0, 1.0)) : edge;
    }
    // 1 / t of the t where eye + (at - eye) t meets the rim, and the planes.
    vec3 way = at - eye;
    float along = dot(eye.xy, way.xy);
    float share = (along + sqrt(along * along + dot(way.xy, way.xy) * (1.0 - out2))) / (1.0 - out2);
    return max(share, abs(way.z) / (1.0 - sign(way.z) * eye.z));
}

// The first cascade whose own volume holds this fragment, and its share of the way to the end of it (cascadeShare).
int selectCascade(vec3 worldPos, int cc, out float edge) {
    // Past the last one's volume `edge` stays as it left it, over 1, so the caller has the shadow faded out by there
    // instead of letting it stop at the edge of the square map.
    edge = 1.0;
    for (int i = 0; i < cc; ++i) {
        edge = cascadeShare(i, worldPos);
        if (edge <= 1.0) {
            return i;
        }
    }
    return cc - 1;
}

// What stands towards the sun past the map of a cascade that holds only what is near it (CsmFrame::firstWhole), from
// `from`, the point where that map begins on the way to the sun of the point the shadow is for, `toNear` metres up from
// it: looked up in the first whole cascade, or the first after it whose square holds it. Everything there is far enough
// over the point for its shadow to be as soft as a shadow gets, which that map draws whole (CascadedShadowPass::
// firstWhole). A thin sheet is shadowed by it as anything else (no `through`): what stands that far over it is no part
// of its own clump.
float sampleBeyond(vec3 from, float toNear, float scatter) {
    int cc = int(cascadedShadow.color_and_misc.w + 0.5);
    int layer = int(cascadedShadow.firstWhole.x + 0.5);
    vec3 proj = worldToShadowUv(layer, from);
    // The cascade picked first, the filter after it once: inside the loop it cost every pixel of the pass, those that
    // never look past a near map as well, a fifth of the pass's time.
    // Handed over to the next one over the outer fifth of its square, as the cascades are over theirs
    // (ShadowCascadedCalculation): a nearer map is wider than the first whole one where it is fitted round a body
    // (RenderData::shadowFocus), and the two draw the same crown each at its own fineness: switched at the square's side,
    // the shadow broke along a straight line on the ground. One of the two a pixel, by the blur's pattern where there is
    // one, and otherwise by the turn each pixel's samples have.
#ifdef SFE_SUN_SHADOW_HANDOVER
    float over = float(SFE_SUN_SHADOW_HANDOVER);
#else
    float over = SFE_SUN_SHADOW_TURN.x;
#endif
    while (layer + 1 < cc) {
        vec2 aside = abs(proj.xy * 2.0 - 1.0);
        if (smoothstep(0.8, 1.0, max(aside.x, aside.y)) <= over && max(aside.x, aside.y) <= 1.0) {
            break;
        }
        ++layer;
        proj = worldToShadowUv(layer, from);
    }
    float worldTexel = cascadedShadow.data[layer].cascade.y;
    float uvTexel = max(cascadedShadow.data[layer].cascade.x, 1.0 / 4096.0);
    float depthRange = max(cascadedShadow.data[layer].cascadeExtra.x, 1e-4);
    float least = max(float(SFE_SUN_SHADOW_LEAST_TEXELS) * worldTexel, scatter * cascadedShadow.data[layer].cascadeExtra.w);
    float bias = 0.1 * cascadedShadow.data[layer].cascade.z * worldTexel / depthRange;
    // What stands past its near plane is pressed onto it (cascadeShadowMap_csm.vs): a point past it is compared a texel
    // under it, the bias taken off. Nearer the plane than the bias, the point came out before what is pressed there and lit: with
    // maps coarse enough for the second to be the first whole one, a crown's shadow was gone from a circle round the player.
    proj.z = clamp(proj.z, bias + worldTexel / depthRange, 1.0);
    return TechniqueVogelCascaded(layer, bias, proj, least / worldTexel * uvTexel, 0.0, toNear, 0.0);
}

// The sun's shadow by cascade `layer` (sampleCascade); by one that holds only what stands near it, and what stands
// further towards the sun (sampleBeyond).
float cascadeShadow(int layer, vec3 worldPos, vec3 Normal, bool card, float scatter) {
    float shadow = sampleCascade(layer, worldPos, Normal, card, scatter);
    if (float(layer) >= cascadedShadow.firstWhole.x - 0.5 || shadow >= 1.0) {
        return shadow;
    }
    float toNear = clamp(worldToShadowUv(layer, worldPos).z, 0.0, 1.0) * max(cascadedShadow.data[layer].cascadeExtra.x, 1e-4);
    vec3 sunward = -normalize(cascadedShadow.direction_intensity.xyz);
    return max(shadow, sampleBeyond(worldPos + sunward * toNear, toNear, scatter));
}

// `card`: a blade or a leaf (sampleCascade). `scatter`: how much the surface scatters light under it, 0 to 1
// (sfeScatters).
float ShadowCascadedCalculation(vec3 fragPosWorldSpace, vec3 Normal, bool card, float scatter)
{
    int cc = int(cascadedShadow.color_and_misc.w + 0.5);
    if (cc < 1) {
        cc = 4;
    }

    float edge = 1.0;
    int layer = selectCascade(fragPosWorldSpace, cc, edge);
    // Past the last circle the shadow has faded out all the way (below): nothing to look up there.
    if (layer + 1 >= cc && edge >= 1.0) {
        return 0.0;
    }
    float blend = smoothstep(kHandoverFrom, 1.0, edge);
    // Only cross-fade into the next cascade when the fragment actually lands inside it.
    // TechniqueVogelCascaded answers "lit" for out-of-range coordinates, so blending towards a
    // cascade that does not cover this fragment faded real shadows out at every boundary.
    bool fade = layer + 1 < cc && blend > 0.0 && shadowUvOk(worldToShadowUv(layer + 1, fragPosWorldSpace));
    // Both cascades looked up and mixed. One of the two picked a pixel by a noise turned each frame, for TAA to average,
    // left the ring flickering between a sharp shadow and a soft one; and it went where the view went, so a standing
    // player's breath swept it over the ground. By a pattern that stands still and a blur that takes it out
    // (SFE_SUN_SHADOW_HANDOVER), one of the two: half the lookups in the ring, though less of their time, the pixels round
    // a pixel reading the other map still.
#ifdef SFE_SUN_SHADOW_HANDOVER
    if (fade) {
        return cascadeShadow(blend > float(SFE_SUN_SHADOW_HANDOVER) ? layer + 1 : layer, fragPosWorldSpace, Normal, card, scatter);
    }
#endif
    float shadow = cascadeShadow(layer, fragPosWorldSpace, Normal, card, scatter);
    if (layer + 1 >= cc) {
        // Nothing past the last cascade to hand over to. Left alone, the shadow stops wherever its square
        // map ends -- four straight lines across the ground, slanted with the light rather than the view.
        // Faded out over the rim of its circle instead, the same shape every other step now has.
        return shadow * (1.0 - smoothstep(kLastFadesFrom, 1.0, edge));
    }

    return fade ? mix(shadow, cascadeShadow(layer + 1, fragPosWorldSpace, Normal, card, scatter), blend) : shadow;
}

#endif
#endif
