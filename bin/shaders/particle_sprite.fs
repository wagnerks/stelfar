#version 450 core
#include "sfe.glsl"
#include "sfe_speck.glsl"
// A speck (particle_sprite.vs): cut to its outline, faded out where it meets what is behind it rather than cut off
// along it.
layout(location = 0) in vec2 vUv;
layout(location = 1) in vec3 vLight;
layout(location = 2) in float vCover;
layout(location = 3) in float vDepth;
layout(location = 4) in float vSoft;
layout(location = 5) in vec4 vScreen;
layout(location = 6) flat in uint vOutline;
layout(location = 7) in vec4 vShape;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};
layout(SFE_SET(0, 4)) uniform sampler2D sceneDepth;
// sfeCellHash of the lattice cells from -256 to 255 each way, those below 0 where repeating puts them
// (ParticleSpritePass): every cell a curled speck's noise reaches, kSpeckNoiseCells a side.
layout(SFE_SET(0, 16)) uniform sampler2D speckNoise;
const float kSpeckNoiseCells = 512.0;
#define SFE_SPECK_FRAGMENT
#include "sfe_user_speck.glsl"

layout(location = 0) out vec4 FragColor;

// sfeValueNoise to the bit, its four corners read in one gather rather than hashed: a curled speck covers much of the
// screen, and the noise is most of its cost.
float speckValueNoise(vec2 p) {
    vec2 cell = floor(p);
    vec2 f = p - cell;
    f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    vec4 h = textureGather(speckNoise, (cell + 1.0) / kSpeckNoiseCells); // (0,1) (1,1) (1,0) (0,0)
    return mix(mix(h.w, h.z, f.x), mix(h.x, h.y, f.x), f.y);
}

// sfeFbm(p, 3) on speckValueNoise.
float speckFbm(vec2 p) {
    float sum = 0.0;
    float amp = 0.5;
    float norm = 0.0;
    for (int i = 0; i < 3; ++i) {
        sum += speckValueNoise(p) * amp;
        norm += amp;
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + vec2(3.1, 7.7);
        amp *= 0.5;
    }
    return sum / norm;
}

// How much of a speck there is at `uv`, by its outline (kSfeSpeck*).
float outlined(uint outline, vec2 uv, vec4 shape, float most) {
    if (outline == kSfeSpeckRound) {
        return 1.0 - smoothstep(0.25, 1.0, length(uv));
    }
    if (outline == kSfeSpeckCurled) {
        // A soft round blot, curled by drifting noise and frayed the more the older it is.
        float age = shape.x;
        float seed = shape.y * 40.0;
        vec2 warp = vec2(speckFbm(uv * 1.5 + vec2(seed, age * 2.0)), speckFbm(uv * 1.5 + vec2(age * 2.0, seed + 7.0))) - 0.5;
        vec2 p = uv + warp * (0.25 + 0.35 * age);
        float blot = 1.0 - smoothstep(0.2, 1.0, length(p));
        // Too thin to show however thick the wisps make it (they are at most 1): not worked out.
        if (blot * most < 0.003) {
            return 0.0;
        }
        return blot * mix(0.45, 1.0, speckFbm(p * 2.5 + vec2(0.0, -age * 1.5) + seed * 0.3));
    }
    if (outline == kSfeSpeckStreak) {
        float across = 1.0 - smoothstep(shape.w, 1.0, abs(uv.x));
        float along = shape.z < 1.0 ? 1.0 - smoothstep(shape.z, 1.0, abs(uv.y)) : 1.0;
        return across * along;
    }
    return sfeUserOutline(outline, uv, shape);
}

void main() {
    float shape = outlined(vOutline, vUv, vShape, max(vCover, max(vLight.r, max(vLight.g, vLight.b))));
    if (shape <= 0.0) {
        discard;
    }
    bool sky;
    vec2 uv = vScreen.xy / vScreen.w * 0.5 + 0.5;
    vec3 behind = sfeSceneViewPosition(sceneDepth, uv, matrices.invProjection, sky);
    float room = sky ? 1e6 : -behind.z - vDepth;
    shape *= clamp(room / vSoft, 0.0, 1.0);
    FragColor = vec4(vLight * shape, vCover * shape);
}
