#version 450 core
#include "sfe.glsl"
#include "sfe_sun_shadow_pass.glsl"
#include "sfe_lod.glsl"
layout(location = 0) out float FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 1)) uniform sampler2D gNormal;
layout(SFE_SET(0, 2)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 3), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 7), std140) uniform SunShadowParams {
    SfeSunShadowPass params;
};

// The sun's shadow (sfe_sun_shadow.glsl) over what is drawn, for the lighting to read (SunShadowPass). Its disk is turned
// by the pixel's place in a 4x4 block, a sixteenth each, the same every frame, and the blur after it (block_blur.cs)
// averages exactly one block back together: sixteen turns to every pixel. A noise that stood still turned it before, and
// left a fine weave over the ground under the trees that TAA cannot take out; turned each frame, the shadows shimmered.
// So too the ring where one cascade hands over to the next: each pixel of the block looks up one of the two, by its
// sixteenth, and the blur mixes them.
#define SFE_SUN_SHADOW_DEPTH SFE_SET(0, 4)
#define SFE_SUN_SHADOW_BLOCK SFE_SET(0, 5)
#define SFE_SUN_SHADOW_MATRICES SFE_SET(0, 6)
#define SFE_SUN_SHADOW_TURN sfeBlockNoise(gl_FragCoord.xy)
#define SFE_SUN_SHADOW_HANDOVER sfeBlockNoise(gl_FragCoord.xy).x
#define SFE_SUN_SHADOW_TERMINATOR sfeBlockNoise(gl_FragCoord.xy).y
#define SFE_SUN_SHADOW_LEAST_TEXELS params.leastTexels
#define SFE_SUN_SHADOW_FOLIAGE_THROUGH params.foliageThrough
// Eight samples a pixel to the blocker search and eight steps to the contact walk below, as the filter's disk takes
// (Shadows/samples): the blur's sixteen turns make 128 of each a block. At 4K 16 each took the pass 1.16-1.20 ms, 8
// 0.73-0.79, the shadow no further from 16's than 16's from itself a few seconds later, its penumbrae at 2x alike.
#define SFE_SUN_SHADOW_BLOCKER_SAMPLES 8
#include "sfe_sun_shadow.glsl"

// What stands between this point and the sun closer than the cascades can tell: a handle off a door, a screw's head, a
// lip, a lever over a dash. The cascades lose it where it stands off its surface by less than they can draw (their
// texels and what they are looked up off the surface along its normal, sampleCascade, a centimetre or two near the eye)
// and its shadow went, or stood off it. Walked toward the sun over params.contactLength through what is drawn (the
// depth), the steps set off by the pixel's place in its 4x4 block as the cascades' disk is turned (the blur puts the
// sixteen back together): in shadow where the walk passes behind something drawn, by less than params.contactThickness
// (behind more it passes behind it, not through it). A leaf or a blade of grass is a card drawn from both sides with no
// thickness to pass through, and its own light through it (Shadows/leaf light): it neither casts it nor takes it; nor
// do fur's strands cast it (kSfeShadeFur), their own shade among them is their own. Fades
// out over the walk's last third, where the cascades take over.
// Nor is what the walk meets of the surface it set out from a shadow on it (sameSurface; `flatWay` is the way the triangle
// drawn here faces): a face is one round thing drawn by flat triangles, and where the sun goes along it the next one stands
// over the walk from this one, a fold that is not there, its shadow a triangle: a nose's bridge, the lids' folds, a wrist.
const float kContactBend = 0.1;

// How far the point met, `away` from here and drawn with the normal `there`, is of the surface here, 1 to 0: the two face
// alike, and the way between them is square to the mean of their normals, as any two points' of a surface bending evenly from
// the one to the other are. Off it by a sine of kContactBend, and by what the triangle here is off its smoothed normal
// (`lean`, a sine too), it is still that; by twice it, a thing of its own.
float sameSurface(vec3 away, vec3 here, vec3 there, float lean) {
    const vec3 between = here + there;
    const float most = kContactBend + lean;
    const float off = abs(dot(away, between)) * inversesqrt(max(dot(away, away) * dot(between, between), 1e-12));
    return (1.0 - smoothstep(most, 2.0 * most, off)) * smoothstep(0.7, 0.9, dot(here, there));
}

float contactShadow(vec3 worldPos, vec3 normal, vec3 flatWay, float scatter, float step) {
    const int STEPS = 8;
    vec3 sunward = -normalize(cascadedShadow.direction_intensity.xyz);
    float facing = smoothstep(0.0, sfeTerminatorBand(scatter), dot(normal, sunward));
    if (facing <= 0.0 || params.contactLength <= 0.0) {
        return 0.0;
    }
    vec3 at = (matrices.view * vec4(worldPos, 1.0)).xyz;
    vec3 toward = mat3(matrices.view) * sunward;
    // A pixel's width where this point is, metres: the walk starts that far off the surface, and what it meets must be
    // that much nearer than it to count, the depth's rounding spared.
    float pixel = 2.0 * -at.z / (matrices.projection[1][1] * float(textureSize(sceneDepth, 0).y));
    vec4 end = matrices.projection * vec4(at + toward * params.contactLength, 1.0);
    vec4 start = matrices.projection * vec4(at, 1.0);
    if (start.w <= 1e-4 || end.w <= 1e-4 ||
        length((end.xy / end.w - start.xy / start.w) * 0.5 * vec2(textureSize(sceneDepth, 0))) < 2.0) {
        return 0.0; // the walk is under two pixels long on screen
    }
    const vec3 from = at;
    const vec3 here = mat3(matrices.view) * normal;
    const float lean = length(cross(normal, flatWay));
    at += here * pixel;
    float shadow = 0.0;
    for (int i = 0; i < STEPS; ++i) {
        float t = (float(i) + step) / float(STEPS);
        vec3 ray = at + toward * (t * params.contactLength);
        vec4 clip = matrices.projection * vec4(ray, 1.0);
        if (clip.w <= 1e-4) {
            break;
        }
        vec2 uv = clip.xy / clip.w * 0.5 + 0.5;
        if (uv.x <= 0.0 || uv.x >= 1.0 || uv.y <= 0.0 || uv.y >= 1.0) {
            break;
        }
        bool sky;
        vec3 drawn = sfeSceneViewPosition(sceneDepth, uv, matrices.invProjection, sky);
        float behind = drawn.z - ray.z; // how far the walk is behind what is drawn there
        if (sky || behind <= pixel || behind >= params.contactThickness) {
            continue;
        }
        // What it passed behind, only once it has: read at every step, the material cost more than the walk.
        vec4 met = textureLod(gMaterial, uv, 0.0);
        if (sfeIsFoliage(met) || sfeIsFur(met)) {
            continue;
        }
        const vec3 metNormal = textureLod(gNormal, uv, 0.0).xyz;
        const vec3 there = mat3(matrices.view) * (metNormal * inversesqrt(max(dot(metNormal, metNormal), 1e-10)));
        shadow = max(shadow, (1.0 - smoothstep(0.67, 1.0, t)) * (1.0 - sameSurface(drawn - from, here, there, lean)));
    }
    return shadow * facing;
}

// The way the triangle drawn at `at` (its position P) faces, off the depth round it: on each axis the neighbour nearer
// in depth, so an edge does not bend it (as ssao.fs takes it). `normal` where there is none to be had.
vec3 drawnWay(ivec2 at, vec3 P, vec3 normal) {
    const vec2 size = vec2(textureSize(sceneDepth, 0));
    vec3 along[2];
    for (int axis = 0; axis < 2; ++axis) {
        const ivec2 one = axis == 0 ? ivec2(1, 0) : ivec2(0, 1);
        const vec2 uvBack = (vec2(max(at - one, ivec2(0))) + 0.5) / size;
        const vec2 uvOn = (vec2(min(at + one, ivec2(size) - 1)) + 0.5) / size;
        const float here = texelFetch(sceneDepth, at, 0).r;
        const bool back = abs(textureLod(sceneDepth, uvBack, 0.0).r - here) < abs(textureLod(sceneDepth, uvOn, 0.0).r - here);
        const vec3 other = sfeScenePosition(sceneDepth, back ? uvBack : uvOn, matrices.invProjection, matrices.invView);
        along[axis] = back ? P - other : other - P;
    }
    const vec3 way = cross(along[0], along[1]);
    const float size2 = dot(way, way);
    if (!(size2 > 1e-8 * dot(along[0], along[0]) * dot(along[1], along[1]))) {
        return normal;
    }
    // Towards the eye, as what is drawn faces it.
    return way * inversesqrt(size2) * (dot(way, matrices.invView[3].xyz - P) < 0.0 ? -1.0 : 1.0);
}

void main() {
    // A texel for every pixel up to 2160 lines, every second each way from there (sfeFullSizePixels: as many as a screen
    // 1080 lines high has), for the pixel at `stride` times its place exactly, as the blur and the lighting take it.
    const ivec2 full = textureSize(sceneDepth, 0);
    const int stride = int(sfeFullSizePixels(float(full.y)));
    const vec2 TexCoords = (vec2(min(ivec2(gl_FragCoord.xy) * stride, full - 1)) + 0.5) / vec2(full);
    const vec3 nSample = texture(gNormal, TexCoords).rgb;
    // Nothing drawn here (the sky): lit, as the blur takes it.
    if (dot(nSample, nSample) < 0.01) {
        FragColor = 0.0;
        return;
    }
    const vec3 FragPos = sfeScenePosition(sceneDepth, TexCoords, matrices.invProjection, matrices.invView);
    const float nLen = length(nSample);
    const vec3 Normal = nLen > 1e-5 ? nSample / nLen : vec3(0.0, 1.0, 0.0);
    // Everywhere, turned from the sun or not: a normal map's bumps turn single pixels of the ground away from a low sun,
    // and the blur takes them in with the rest.
    const vec4 material = texture(gMaterial, TexCoords);
    const bool foliage = sfeIsFoliage(material);
    const vec3 flatWay = foliage ? Normal : drawnWay(min(ivec2(gl_FragCoord.xy) * stride, full - 1), FragPos, Normal);
    const float scatter = sfeScatters(nSample, material.r);
    float shadow = ShadowCascadedCalculation(FragPos, Normal, foliage, scatter);
    if (!foliage && shadow < 1.0) {
        shadow = max(shadow, contactShadow(FragPos, Normal, flatWay, scatter, SFE_SUN_SHADOW_TURN.x));
    }
    FragColor = shadow;
}
