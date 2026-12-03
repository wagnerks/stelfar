#version 450 core
#include "sfe.glsl"
// The blur after a pass whose pattern each texel of a 4x4 block takes its own sixteenth of (sfeBlockNoise): after ssao.fs
// (SSAOPass) and sun_shadow.fs (SunShadowPass), by Render::BlockBlur. It averages exactly one block back together, so
// nothing is left of the pattern on a surface and nothing changes from frame to frame. A texel of the input stands for the
// full-size pixel at `scale` times its place, its position from that pixel's depth exactly, so a texel by an edge is
// weighed by the surface it was worked out for. Written with it, in green, how far that surface is from the eye along the
// view, negative on a leaf, 0 where nothing was drawn: what a reader bringing it back to each pixel weighs the texels by,
// with no read of the full-size depth and material at each (deferred_shading.fs, upsampled).
// A work group a tile of 16 x 16 texels: the tile and the two texels round it read once into shared memory (where each
// texel is, whether it is a leaf, its value), and each texel's taps taken from there. As a fragment a texel, each texel
// read the depth, the material and the input 79 times, and worked out where each tap was again.
layout(local_size_x = 16, local_size_y = 16) in;

layout(SFE_SET(0, 0)) uniform sampler2D source;
layout(SFE_SET(0, 1)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 2)) uniform sampler2D gMaterial;
layout(SFE_SET(0, 3), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 4), rg16f) uniform writeonly image2D blurred;

// Mirrors BlockBlur::Params.
SFE_PUSH_BLOCK BlockBlurParams {
    float tolPerMetre; // a tap counts for little past this many metres a metre from the eye off the centre's plane
    float tolBase;     // and this many more
    float skyValue;    // where nothing was drawn
    int scale;         // a texel of the input stands for the full-size pixel at this many times its place
} params;

const int kTile = 16;
const int kSide = kTile + 4; // two texels each side: the 5 x 5 taps
shared vec4 sPlace[kSide * kSide]; // xyz where it is, in view space; w 1 a leaf, 0 not, -1 nothing drawn
shared float sValue[kSide * kSide];

void main() {
    const ivec2 size = textureSize(source, 0);
    const vec2 texelFull = 1.0 / vec2(textureSize(sceneDepth, 0));
    const ivec2 origin = ivec2(gl_WorkGroupID.xy) * kTile - 2;
    for (int i = int(gl_LocalInvocationIndex); i < kSide * kSide; i += kTile * kTile) {
        const ivec2 t = clamp(origin + ivec2(i % kSide, i / kSide), ivec2(0), size - 1);
        bool sky;
        const vec3 at = sfeSceneViewPosition(sceneDepth, (vec2(t * params.scale) + 0.5) * texelFull, matrices.invProjection, sky);
        const float leaf = sfeIsFoliage(texelFetch(gMaterial, t * params.scale, 0)) ? 1.0 : 0.0;
        sPlace[i] = vec4(at, sky ? -1.0 : leaf);
        sValue[i] = texelFetch(source, t, 0).r;
    }
    memoryBarrierShared();
    barrier();

    const ivec2 t = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(t, size))) {
        return;
    }
    const ivec2 local = ivec2(gl_LocalInvocationID.xy) + 2;
    const int middle = local.y * kSide + local.x;
    const vec4 centre = sPlace[middle];
    if (centre.w < -0.5) {
        imageStore(blurred, t, vec4(params.skyValue, 0.0, 0.0, 0.0));
        return;
    }
    const vec3 p0 = centre.xyz;

    // A tap is weighed by how far it lies off the centre's plane (from the depth round it), not by how far it is: on the
    // ground seen low neighbouring texels are metres apart along it, and a plain distance left the blur only the texels
    // beside, across the view, so the noise stood in streaks. Off the plane by more than a few centimetres a metre of
    // distance (an edge, what stands behind) it counts for nothing. The texels beside, as the edge of the input has them
    // (the tile holds them clamped to it).
    const vec4 px = sPlace[middle + 1];
    const vec4 py = sPlace[middle + kSide];
    const vec4 mx = sPlace[middle - 1];
    const vec4 my = sPlace[middle - kSide];
    const vec3 dpx = (px.w < -0.5 ? vec3(0.0) : px.xyz) - p0;
    const vec3 dpy = (py.w < -0.5 ? vec3(0.0) : py.xyz) - p0;
    const vec3 dmx = (mx.w < -0.5 ? vec3(0.0) : mx.xyz) - p0;
    const vec3 dmy = (my.w < -0.5 ? vec3(0.0) : my.xyz) - p0;
    const vec3 dx = px.w < -0.5 || (mx.w >= -0.5 && abs(dmx.z) < abs(dpx.z)) ? -dmx : dpx;
    const vec3 dy = py.w < -0.5 || (my.w >= -0.5 && abs(dmy.z) < abs(dpy.z)) ? -dmy : dpy;
    vec3 plane = cross(dx, dy);
    const float plane2 = dot(plane, plane);
    // Degenerate only for the angle between the two steps, not their size: a millimetre a pixel near the eye made the
    // cross product smaller than any fixed bound, and the ground there turned to face the eye in a hard line.
    plane = plane2 > 1e-8 * dot(dx, dx) * dot(dy, dy) ? plane * inversesqrt(plane2) : vec3(0.0, 0.0, 1.0);
    const float tolerance = params.tolPerMetre * -p0.z + params.tolBase;
    const float leaf = centre.w;
    float sum = 0.0;
    float wsum = 0.0;
    for (int y = -2; y <= 2; ++y) {
        for (int x = -2; x <= 2; ++x) {
            const int k = middle + y * kSide + x;
            const vec4 tap = sPlace[k];
            if (tap.w < -0.5) {
                continue;
            }
            const float off = dot(tap.xyz - p0, plane) / tolerance;
            // Half weight on the outer ring: the two texels four apart are the same sixteenth of the 4x4 block, so every
            // sixteenth counts once, centred.
            float w = (abs(x) == 2 ? 0.5 : 1.0) * (abs(y) == 2 ? 0.5 : 1.0) * exp(-off * off);
            // A leaf or a blade: the two are not blurred into each other, or a tuft's grey spreads on the ground round it.
            w *= tap.w == leaf ? 1.0 : 0.02;
            sum += sValue[k] * w;
            wsum += w;
        }
    }
    imageStore(blurred, t, vec4(wsum > 1e-6 ? sum / wsum : sValue[middle], leaf > 0.5 ? p0.z : -p0.z, 0.0, 0.0));
}
