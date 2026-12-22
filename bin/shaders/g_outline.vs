#version 450 core
#include "sfe.glsl"
#include "sfe_outline.glsl"
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aTexCoords;

layout(location = 0) out vec2 TexCoord;

// The pixels the outlined instances in view cover, written by their cull (GpuScene::ScreenBox): least x and y, most x and
// y, in the screen's pixels from its uv's origin; least past most when none is in view. Then the screen's size.
layout(SFE_SET(0, 39), std430) readonly buffer OutlinedBox {
    uvec4 box;
    uvec2 size;
} outlined;

// The screen's quad drawn over that box alone, grown by the glow's reach (sfe_outline.glsl) and a pixel for the jitter the
// mask is drawn with: past it the glow is 0, which the pass's clear leaves. Nothing when nothing outlined is in view.
void main() {
    if (outlined.box.x > outlined.box.z || outlined.box.y > outlined.box.w) {
        TexCoord = vec2(0.0);
        gl_Position = vec4(2.0, 2.0, 0.0, 1.0);
        return;
    }
    vec2 size = vec2(max(outlined.size, uvec2(1u)));
    float reach = float(kSfeGlowTaps) * kSfeGlowStep + 1.0;
    vec2 least = clamp((vec2(outlined.box.xy) - reach) / size, 0.0, 1.0);
    vec2 most = clamp((vec2(outlined.box.zw) + reach) / size, 0.0, 1.0);
    TexCoord = mix(least, most, aTexCoords);
    gl_Position = vec4(TexCoord * 2.0 - 1.0, 0.0, 1.0);
}
