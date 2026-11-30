#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
// The clouds' target as sky_clouds.fs drew it, its texels with nothing to carry over (marked alpha -2: come into the
// picture as the camera turns, into sight past what hid it, the first frame) filled from the texels marched this frame
// round them, one of each two by two (carry.zw), read smoothly between them as a target half the size would be: the
// clouds there as soft as a coarser march for the few frames till each texel's own turn, where the two by two's own
// march alone stood in steps along a cloud's edge. The rest as drawn. SkyPass draws it into the target the sky reads and
// the next frame carries over from.
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 28)) uniform sampler2D cloudsDrawn;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
    // SkyPass::CloudBlock's own (sky_clouds.fs).
    mat4 turnBefore;
    ivec4 carry;
    ivec4 target;
} sky;

void main() {
    ivec2 texel = ivec2(gl_FragCoord.xy);
    vec4 drawn = texelFetch(cloudsDrawn, texel, 0);
    if (drawn.a > -1.5) {
        FragColor = drawn;
        return;
    }
    // The four marched texels round this one, every other each way, and how near it is to each.
    vec2 between = vec2(texel - sky.carry.zw) * 0.5;
    ivec2 low = ivec2(floor(between));
    vec2 f = between - vec2(low);
    vec4 sum = vec4(0.0);
    float weights = 0.0;
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            ivec2 at = (low + ivec2(x, y)) * 2 + sky.carry.zw;
            float weight = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
            if (weight <= 0.0 || any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, sky.target.xy))) {
                continue;
            }
            vec4 marched = texelFetch(cloudsDrawn, at, 0);
            // Only those with clouds: none marked (the sky showing in none of their pixels).
            if (marched.a >= 0.0) {
                sum += weight * marched;
                weights += weight;
            }
        }
    }
    FragColor = weights > 0.0 ? sum / weights : vec4(0.0);
}
