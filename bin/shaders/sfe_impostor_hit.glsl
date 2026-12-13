#ifndef SFE_IMPOSTOR_HIT_GLSL
#define SFE_IMPOSTOR_HIT_GLSL
// Where an eye's ray meets a shape's impostor and what its frames show there: drawn by impostor.fs, measured against the
// shape's triangles by impostor_measure.cs, so what is measured is what is drawn; and in C++ by the tests apart from the
// GPU's raster (FarFormMeasure) -- f-suffixed literals and no swizzles, which C++ takes too. The includer says first how a frame is read at a point of it (0..1
// across it each way), with nothing of its own beside it read:
//   vec4 sfeImpostorReadColour(uint frame, vec2 uv) -- the albedo (linear) and how much is covered, the albedo times it;
//   vec4 sfeImpostorReadShape(uint frame, vec2 uv)  -- the normal in the shape's space and the depth towards the frame's
//                                                      eye (a share of the radius, -1..1), each as 0..1 and times the cover.
#include "sfe_impostor.glsl"

struct SfeImpostorHit {
    vec3 p;          // the point the ray meets, from the shape's centre
    float covered;   // how much of it the frames cover, by their weights
    vec3 albedo;     // by their weights, times the cover
    vec4 shape;      // the same
    uint mostFrame;  // the frame most of it comes from (weight times cover), and where in it
    vec2 mostUv;
    float mostCover; // that frame's cover there
};

// The ray from `from` (a point on it, from the shape's centre) along `d` (unit, away from the eye) met with a shape of
// `radius` whose way to the eye falls between `frames` by `weights` (sfeImpostorFramesAt): where it crosses the plane through
// the centre of the frame the way falls nearest, then once more where it crosses the depth that frame holds there (none
// there: that plane); and the three frames read at that one point, so what each saw lands where it is, each by its weight.
// A frame the ray runs along (within 0.05 of square to its way) or that does not hold the point sees nothing of it.
SfeImpostorHit sfeImpostorHit(vec3 from, vec3 d, uvec4 frames, vec4 weights, bool hemi, float radius) {
    float span = 2.0f * radius;
    uint nearest = weights.y > weights.x ? (weights.z > weights.y ? 2u : 1u) : (weights.z > weights.x ? 2u : 0u);
    SfeImpostorHit hit;
    hit.p = from - d * dot(from, d);
    {
        uint frame = frames[nearest];
        vec3 D;
        sfeImpostorDecode(sfeImpostorFramePlace(frame % kSfeImpostorFrames), sfeImpostorFramePlace(frame / kSfeImpostorFrames), hemi, D.x, D.y, D.z);
        vec3 R;
        vec3 U;
        sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
        float facing = dot(d, D);
        if (facing < -0.05f) {
            vec3 p = from - d * (dot(from, D) / facing);
            vec2 uv = vec2(dot(p, R), dot(p, U)) / span + 0.5f;
            hit.p = p;
            if (all(greaterThanEqual(uv, vec2(0.0f))) && all(lessThanEqual(uv, vec2(1.0f)))) {
                float here = sfeImpostorReadColour(frame, uv).a;
                // All a frame holds is times its cover.
                if (here > 1.0f / 255.0f) {
                    float depth = (sfeImpostorReadShape(frame, uv).a / here * 2.0f - 1.0f) * radius;
                    hit.p = from + d * ((depth - dot(from, D)) / facing);
                }
            }
        }
    }
    hit.covered = 0.0f;
    hit.albedo = vec3(0.0f);
    hit.shape = vec4(0.0f);
    hit.mostFrame = frames[nearest];
    hit.mostUv = vec2(0.5f);
    hit.mostCover = 1.0f;
    float most = 0.0f;
    for (uint k = 0u; k < 3u; ++k) {
        uint frame = frames[k];
        float weight = weights[k];
        if (weight <= 0.0f) {
            continue;
        }
        vec3 D;
        sfeImpostorDecode(sfeImpostorFramePlace(frame % kSfeImpostorFrames), sfeImpostorFramePlace(frame / kSfeImpostorFrames), hemi, D.x, D.y, D.z);
        vec3 R;
        vec3 U;
        sfeImpostorAxes(D.x, D.y, D.z, R.x, R.y, R.z, U.x, U.y, U.z);
        if (dot(d, D) > -0.05f) {
            continue;
        }
        vec2 uv = vec2(dot(hit.p, R), dot(hit.p, U)) / span + 0.5f;
        if (any(lessThan(uv, vec2(0.0f))) || any(greaterThan(uv, vec2(1.0f)))) {
            continue;
        }
        vec4 colour = sfeImpostorReadColour(frame, uv);
        float share = weight * colour.a;
        hit.covered += share;
        hit.albedo += weight * vec3(colour);
        hit.shape += weight * sfeImpostorReadShape(frame, uv);
        if (share > most) {
            most = share;
            hit.mostCover = colour.a;
            hit.mostFrame = frame;
            hit.mostUv = uv;
        }
    }
    return hit;
}
#endif
