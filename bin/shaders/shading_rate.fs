#version 450 core
#include "sfe.glsl"
// The rate each block of the G-buffer is shaded at, a texel a block (GeometryPass::updateShadingRate), from the frame
// before as it was shown: where two pixels side by side differed by less than `error` all over the block, one fragment
// shades both. Each pixel's look is taken from where it was then (the G-buffer's velocity, the motion it moved by),
// so a block is judged by what it shows now. The value: (log2 width << 2) | log2 height, 0 a pixel a fragment.
layout(location = 0) out uint rate;
layout(location = 0) in vec2 TexCoords;

// The frame before, as shown (FrameId::Final): tone mapped, of any size.
layout(SFE_SET(0, 0)) uniform sampler2D picture;
// That frame's G-buffer velocity: a pixel at uv was at uv - velocity the frame before it.
layout(SFE_SET(0, 1)) uniform sampler2D velocity;

layout(SFE_SET(0, 15), std140) uniform Params {
    vec4 render; // xy: the render's size in pixels; z: a block's pixels a side; w: the mean difference two pixels may have
} params;

float luma(vec3 c) {
    return dot(clamp(c, 0.0, 1.0), vec3(0.2126, 0.7152, 0.0722));
}

void main() {
    const vec2 size = params.render.xy;
    const int n = int(params.render.z);
    const ivec2 first = ivec2(gl_FragCoord.xy) * n;
    const vec2 texel = 1.0 / size;
    float across = 0.0;
    float down = 0.0;
    float quads = 0.0;
    // Each 2 x 2 of the block: its pixels' differences across and down, as a fragment two wide or two high would lose.
    for (int y = 0; y < n; y += 2) {
        for (int x = 0; x < n; x += 2) {
            const ivec2 p = first + ivec2(x, y);
            if (float(p.x + 1) >= size.x || float(p.y + 1) >= size.y) {
                continue;
            }
            const vec2 middle = vec2(p + 1) * texel;
            const vec2 was = middle - texture(velocity, middle).xy;
            const float a = luma(texture(picture, was + texel * vec2(-0.5, -0.5)).rgb);
            const float b = luma(texture(picture, was + texel * vec2(0.5, -0.5)).rgb);
            const float c = luma(texture(picture, was + texel * vec2(-0.5, 0.5)).rgb);
            const float d = luma(texture(picture, was + texel * vec2(0.5, 0.5)).rgb);
            across += abs(a - b) + abs(c - d);
            down += abs(a - c) + abs(b - d);
            quads += 2.0;
        }
    }
    const float most = params.render.w * max(quads, 1.0);
    rate = (across < most ? 4u : 0u) | (down < most ? 1u : 0u);
}
