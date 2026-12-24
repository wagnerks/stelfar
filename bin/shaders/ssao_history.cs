#version 450 core
#include "sfe.glsl"
// The ambient occlusion of a texel gathered over the frames, between ssao.fs and its blur (SSAOPass). A texel stands for
// one full-size pixel in many (sixteen at 4K), and TAA's jitter puts that pixel on another thread, rivet or edge each
// frame: what it found shook from frame to frame, in blots four pixels wide that TAA's own clamp, a pixel's neighbours,
// took for a change of the scene. Here each texel takes up what the same surface had a frame ago -- where its motion says
// it was, by how far it then lay from the eye -- and is started anew only where that surface was not there.
// What covers a surface moves without it (a foot over the ground), and the surface's own motion tells nothing of that: what
// was gathered is held to what this frame finds round the texel, within the error that has.
// r the occlusion, g how far along the view its surface lies (0 the sky), b how many frames it holds.
// A work group a tile of 16 x 16 texels, read once with the two texels round it, as block_blur.cs has it.
layout(local_size_x = 16, local_size_y = 16) in;

layout(SFE_SET(0, 0)) uniform sampler2D source;
layout(SFE_SET(0, 1)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 2)) uniform sampler2D velocity;
layout(SFE_SET(0, 3), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 4), rgba16f) uniform writeonly image2D gathered;
layout(SFE_SET(0, 5)) uniform sampler2D history;

SFE_PUSH_BLOCK SsaoHistoryParams {
    int scale;  // a texel stands for the full-size pixel at this many times its place
    int fresh;  // 1: nothing before this frame
    float most; // frames held
    float pad;
} params;

const int kTile = 16;
const int kSide = kTile + 4;
shared vec2 sFound[kSide * kSide]; // x this frame's occlusion, y how far along the view its surface lies, 0 the sky

vec2 fullTexel() {
    return 1.0 / vec2(textureSize(sceneDepth, 0));
}

// How far along the view what is drawn at `uv` lies.
float awayAt(vec2 uv) {
    bool sky;
    const float z = sfeSceneViewPosition(sceneDepth, uv, matrices.invProjection, sky).z;
    return sky ? 0.0 : -z;
}

void main() {
    const ivec2 size = textureSize(source, 0);
    const vec2 one = fullTexel();
    const ivec2 origin = ivec2(gl_WorkGroupID.xy) * kTile - 2;
    for (int i = int(gl_LocalInvocationIndex); i < kSide * kSide; i += kTile * kTile) {
        const ivec2 k = clamp(origin + ivec2(i % kSide, i / kSide), ivec2(0), size - 1);
        sFound[i] = vec2(texelFetch(source, k, 0).r, awayAt((vec2(k * params.scale) + 0.5) * one));
    }
    memoryBarrierShared();
    barrier();

    const ivec2 t = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(t, size))) {
        return;
    }
    const ivec2 local = ivec2(gl_LocalInvocationID.xy) + 2;
    const int middle = local.y * kSide + local.x;
    const float now = sFound[middle].x;
    const float lies = sFound[middle].y;
    if (lies <= 0.0) {
        imageStore(gathered, t, vec4(1.0, 0.0, 0.0, 0.0));
        return;
    }
    vec4 kept = vec4(now, lies, 1.0, 0.0);
    const ivec2 at = t * params.scale;
    const vec2 uv = (vec2(at) + 0.5) * one;
    const vec2 before = uv - texelFetch(velocity, at, 0).xy;
    if (params.fresh == 0 && all(greaterThanEqual(before, vec2(0.0))) && all(lessThanEqual(before, vec2(1.0)))) {
        // How much further the surface goes a texel across and down: the lesser side, an edge does not tilt it.
        const float right = awayAt(uv + vec2(one.x, 0.0)) - lies;
        const float left = lies - awayAt(uv - vec2(one.x, 0.0));
        const float below = awayAt(uv + vec2(0.0, one.y)) - lies;
        const float above = lies - awayAt(uv - vec2(0.0, one.y));
        const vec2 slope = vec2(abs(right) < abs(left) ? right : left, abs(below) < abs(above) ? below : above) * float(params.scale);
        const float tilt = 0.5 * (abs(slope.x) + abs(slope.y));

        // How far it lay from the eye a frame ago.
        bool none;
        const vec3 p = sfeSceneViewPosition(sceneDepth, uv, matrices.invProjection, none);
        const float away = (matrices.prevPVNoJitter * (matrices.invView * vec4(p, 1.0))).w;

        const vec2 h = (before / one - 0.5) / float(params.scale);
        const ivec2 base = ivec2(floor(h));
        const float within = 0.012 * away + 0.03 + tilt;
        // The four round it, and the ring past them for little: at an edge the texel's own turn is the other surface's as
        // often as not, while the one beside it has kept this one's.
        vec2 sum = vec2(0.0);
        float weights = 0.0;
        for (int y = -1; y <= 2; ++y) {
            for (int x = -1; x <= 2; ++x) {
                const ivec2 k = base + ivec2(x, y);
                if (any(lessThan(k, ivec2(0))) || any(greaterThanEqual(k, size))) {
                    continue;
                }
                const vec3 was = texelFetch(history, k, 0).rgb;
                const vec2 off = vec2(k) - h;
                if (was.g <= 0.0 || abs(was.g - away - dot(slope, off)) > within) {
                    continue;
                }
                const vec2 near = max(1.0 - abs(off), vec2(0.0));
                const float w = near.x * near.y + 0.004 * exp(-dot(off, off));
                sum += was.rb * w;
                weights += w;
            }
        }
        if (weights > 1e-4) {
            sum /= weights;
            // This frame's own mean over the sixteen turns of the pattern round the texel on its surface (each once, as
            // block_blur.cs weighs them), and three times its error: what lies further off was gathered under something
            // that has moved since. Of a few texels alone little is known, so they hold it to little.
            float count = 0.0;
            vec2 moments = vec2(0.0);
            for (int y = -2; y <= 2; ++y) {
                for (int x = -2; x <= 2; ++x) {
                    const vec2 tap = sFound[middle + y * kSide + x];
                    if (tap.y <= 0.0 || abs(tap.y - lies - dot(slope, vec2(x, y))) > within) {
                        continue;
                    }
                    const float w = (abs(x) == 2 ? 0.5 : 1.0) * (abs(y) == 2 ? 0.5 : 1.0);
                    moments += vec2(tap.x, tap.x * tap.x) * w;
                    count += w;
                }
            }
            moments /= count;
            const float spread = max(moments.y - moments.x * moments.x, 0.0) + 0.25 / (count * count);
            const float error = 3.0 * sqrt(spread / count);
            const float held = clamp(sum.x, moments.x - error, moments.x + error);
            const float frames = min(sum.y + 1.0, params.most);
            kept.r = mix(held, now, 1.0 / frames);
            kept.b = frames;
        }
    }
    imageStore(gathered, t, kept);
}
