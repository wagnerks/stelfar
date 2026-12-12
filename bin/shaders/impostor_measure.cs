#version 450 core
#include "sfe.glsl"
// How far a shape's impostor strays from its triangles (renderModule/PictureMeasure.h), from each way it is measured from
// (kSfeImpostorTests, sfeImpostorTestPlace) a work group: the triangles' picture from there, which the bake made past its
// frames (impostor_bake.vs), against the impostor's from there as impostor.fs draws it (sfe_impostor_hit.glsl) from the
// frames as the bake made them -- both its texels along a side, straight along the way over the sphere round the shape.
// Their difference, each texel's cover and its albedo times it, the impostor's less the triangles', looked at square by
// square, a texel, 2, 4 ... the whole picture a side: the most a square's mean differs by at each written, kScales floats a
// way (those past the whole picture 0), which SceneImpostors takes the most of over the ways.
// A thread a block of the picture, a sixteenth of it along each side, its squares up to the block as it goes; the larger from
// the blocks' sums.
layout(local_size_x = 16, local_size_y = 16) in;

// The bake's colour and shape, a layer a frame and then a layer a way measured from, read as their texels lie between
// texels, none past a frame's edge.
layout(SFE_SET(0, 0)) uniform sampler2DArray bakeColour;
layout(SFE_SET(0, 1)) uniform sampler2DArray bakeShape;
layout(SFE_SET(0, 2), std430) writeonly buffer Measured {
    float measured[];
};

// SceneImpostors::MeasurePush: the job's first float in `measured`, and the shape's impostor kind (kSfeImpostorHemi).
SFE_PUSH_BLOCK ImpostorMeasure {
    uint first;
    uint flags;
    uint pad0;
    uint pad1;
} job;

vec4 sfeImpostorReadColour(uint frame, vec2 uv) {
    return textureLod(bakeColour, vec3(uv, float(frame)), 0.0);
}
vec4 sfeImpostorReadShape(uint frame, vec2 uv) {
    return textureLod(bakeShape, vec3(uv, float(frame)), 0.0);
}
#include "sfe_impostor_hit.glsl"

const uint kScales = 8u;   // PictureMeasure::kScales
const uint kSide = 2u * kSfeImpostorTexels; // the bake's texels along a side (SceneImpostors' kBakeTexels)
const uint kBlock = kSide / 16u;            // a thread's block's along a side
const uint kThreads = 256u;
shared uint sMost[kScales]; // each scale's most, a float's bits (none below 0: ordered as the floats are)
shared vec4 sSum[kThreads];

float largestOf(vec4 v) {
    vec4 a = abs(v);
    return max(max(a.x, a.y), max(a.z, a.w));
}

// The way this work group measures from, and the frames it falls between.
uint wayIndex;
bool wayHemi;
vec3 wayD;
vec3 wayR;
vec3 wayU;
uvec4 wayFrames;
vec4 wayWeights;

// A texel's difference: the impostor's cover and albedo times it less the triangles'.
vec4 differs(uvec2 texel) {
    vec2 at = (vec2(texel) + 0.5) / float(kSide) * 2.0 - 1.0;
    vec3 from = wayR * at.x + wayU * at.y + wayD;
    SfeImpostorHit hit = sfeImpostorHit(from, -wayD, wayFrames, wayWeights, wayHemi, 1.0);
    vec4 triangles = texelFetch(bakeColour, ivec3(texel, int(kSfeImpostorFrames * kSfeImpostorFrames + wayIndex)), 0);
    return vec4(hit.covered - triangles.a, hit.albedo - triangles.rgb * triangles.a);
}

void main() {
    uint index = gl_LocalInvocationIndex;
    if (index < kScales) {
        sMost[index] = 0u;
    }
    wayIndex = gl_WorkGroupID.x;
    wayHemi = (job.flags & kSfeImpostorHemi) != 0u;
    float u = sfeImpostorTestPlace(wayIndex % (kSfeImpostorFrames - 1u));
    float v = sfeImpostorTestPlace(wayIndex / (kSfeImpostorFrames - 1u));
    sfeImpostorDecode(u, v, wayHemi, wayD.x, wayD.y, wayD.z);
    sfeImpostorAxes(wayD.x, wayD.y, wayD.z, wayR.x, wayR.y, wayR.z, wayU.x, wayU.y, wayU.z);
    uint f0;
    uint f1;
    uint f2;
    float w0;
    float w1;
    float w2;
    sfeImpostorFramesAt(u, v, f0, f1, f2, w0, w1, w2);
    wayFrames = uvec4(f0, f1, f2, 0u);
    wayWeights = vec4(w0, w1, w2, 0.0);
    barrier();

    // The block's texels, then its squares of 2, 4 ... kBlock texels a side, each the sum of four of the last.
    uvec2 base = gl_LocalInvocationID.xy * kBlock;
    vec4 sums[kBlock * kBlock];
    float most = 0.0;
    for (uint y = 0u; y < kBlock; ++y) {
        for (uint x = 0u; x < kBlock; ++x) {
            vec4 d = differs(base + uvec2(x, y));
            most = max(most, largestOf(d));
            sums[y * kBlock + x] = d;
        }
    }
    atomicMax(sMost[0], floatBitsToUint(most));
    uint scale = 1u;
    float area = 1.0;
    for (uint side = kBlock; side > 1u; side /= 2u, ++scale) {
        uint next = side / 2u;
        area *= 4.0;
        most = 0.0;
        // In place: each sum goes no later in the list than the first it is made of.
        for (uint y = 0u; y < next; ++y) {
            for (uint x = 0u; x < next; ++x) {
                vec4 s = sums[(2u * y) * side + 2u * x] + sums[(2u * y) * side + 2u * x + 1u] + sums[(2u * y + 1u) * side + 2u * x]
                    + sums[(2u * y + 1u) * side + 2u * x + 1u];
                sums[y * next + x] = s;
                most = max(most, largestOf(s) / area);
            }
        }
        atomicMax(sMost[scale], floatBitsToUint(most));
    }

    // The larger squares from the blocks' sums, four to one, up to the whole picture.
    sSum[index] = sums[0];
    barrier();
    for (uint side = kSide / kBlock; side > 1u; side /= 2u, ++scale) {
        uint next = side / 2u;
        area *= 4.0;
        vec4 s = vec4(0.0);
        if (index < next * next) {
            uint x = index % next;
            uint y = index / next;
            s = sSum[(2u * y) * side + 2u * x] + sSum[(2u * y) * side + 2u * x + 1u] + sSum[(2u * y + 1u) * side + 2u * x]
                + sSum[(2u * y + 1u) * side + 2u * x + 1u];
        }
        barrier();
        if (index < next * next) {
            sSum[index] = s;
            atomicMax(sMost[scale], floatBitsToUint(largestOf(s) / area));
        }
        barrier();
    }
    if (index < kScales) {
        measured[job.first + wayIndex * kScales + index] = uintBitsToFloat(sMost[index]);
    }
}
