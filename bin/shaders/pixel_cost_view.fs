#version 450 core
#include "sfe.glsl"
// SFE_PIXEL_COST_VIEW: the pixel cost view's own picture (PixelCostPass), never timed itself (Render::PixelCost). Each
// pixel's cycles, as every timed fragment shader of the frame added them up where it drew (overdraw summed), the
// buffer's regions summed: a pass drawn at half the size adds to the next region, its texel's cycles shared among the
// four pixels it covers. Shown as heat over the picture in grey, from `least` cycles (dark blue) to `most` (white) on a
// log scale; what was not timed at all, the picture alone. Along the foot the scale, a tick and its count at each power
// of ten.
layout(location = 0) in vec2 TexCoords;
layout(location = 0) out vec4 FragColor;

// The regions, each a head (its width, its height, two words more) and its pixels row by row (PixelCostRegion).
layout(SFE_SET(0, 0), std430) readonly buffer SfePixelCost { uint words[]; };
layout(SFE_SET(0, 1)) uniform sampler2D picture;

// Mirrors PixelCostPass::Params.
SFE_PUSH_BLOCK PixelCostParams {
    float least;    // the cycles at the scale's foot
    float most;     // and at its head
    vec2 costSize;  // the first region's: the size the scene is drawn at
    vec2 viewSize;  // this picture's, the resolved one
    int levels;     // the regions of the render size and its halves, five
    float pad;
    uvec4 offsets;  // the first four's first words
    uint offset4;   // the fifth's
} params;

// Region `level`'s cycles at its texel over `at`, shared among the pixels it covers; out of it, nothing.
float cyclesAt(uint offset, ivec2 at, int level) {
    const ivec2 texel = at >> level;
    const uint width = words[offset];
    const uint height = words[offset + 1u];
    if (texel.x < 0 || texel.y < 0 || uint(texel.x) >= width || uint(texel.y) >= height) {
        return 0.0;
    }
    return float(words[offset + 4u + uint(texel.y) * width + uint(texel.x)]) / float(1 << (2 * level));
}

// Dark blue, blue, green, yellow, red, white, evenly along 0..1.
vec3 heat(float t) {
    const vec3 stops[6] = vec3[6](vec3(0.04, 0.06, 0.30), vec3(0.10, 0.35, 0.95), vec3(0.10, 0.80, 0.45),
                                  vec3(0.98, 0.88, 0.12), vec3(0.95, 0.22, 0.08), vec3(1.00, 1.00, 1.00));
    const float x = clamp(t, 0.0, 1.0) * 5.0;
    const int i = min(int(x), 4);
    return mix(stops[i], stops[i + 1], x - float(i));
}

// Where `cycles` lies on the scale, 0..1.
float scaleOf(float cycles) {
    return log(max(cycles, 1.0) / params.least) / log(params.most / params.least);
}

// 3 x 5 glyphs, three bits a row from the top, the top row in the highest bits: 0, 1, k, M.
const int kGlyphs[4] = int[4](0x7B6F, 0x2C97, 0x4BAD, 0x5FED);

bool glyphBit(int glyph, ivec2 cell) {
    const int bit = (4 - cell.y) * 3 + (2 - cell.x);
    return ((kGlyphs[glyph] >> bit) & 1) != 0;
}

void main() {
    const vec3 seen = texture(picture, TexCoords).rgb;
    const float grey = dot(seen, vec3(0.2126, 0.7152, 0.0722));

    const ivec2 at = ivec2(gl_FragCoord.xy * params.costSize / params.viewSize);
    const float cycles = cyclesAt(params.offsets.x, at, 0) + cyclesAt(params.offsets.y, at, 1)
        + cyclesAt(params.offsets.z, at, 2) + cyclesAt(params.offsets.w, at, 3) + cyclesAt(params.offset4, at, 4);
    vec3 color = cycles > 0.0 ? heat(scaleOf(cycles)) * (0.7 + 0.3 * sqrt(grey)) : vec3(grey * 0.45);

    // The scale: a band at the foot, the ramp across its middle, each power of ten's tick and count over it.
    const float u = max(1.0, floor(params.viewSize.y / 540.0));
    const vec2 p = gl_FragCoord.xy;
    const float x0 = params.viewSize.x * 0.1;
    const float x1 = params.viewSize.x * 0.9;
    if (p.y < 18.0 * u) {
        color *= 0.2;
        if (p.y >= 3.0 * u && p.y < 9.0 * u && p.x >= x0 && p.x < x1) {
            color = heat((p.x - x0) / (x1 - x0));
        }
        const int first = int(ceil(log(params.least) / log(10.0) - 1e-4));
        const int last = min(int(floor(log(params.most) / log(10.0) + 1e-4)), 8);
        for (int e = max(first, 0); e <= last; ++e) {
            const float tx = mix(x0, x1, scaleOf(pow(10.0, float(e))));
            if (abs(p.x - tx) < 0.5 * u && p.y >= 2.0 * u && p.y < 10.0 * u) {
                color = vec3(0.0);
            }
            // "1", then e mod 3 noughts, then k or M.
            const int zeros = e % 3;
            const int suffix = e >= 6 ? 3 : (e >= 3 ? 2 : -1);
            const int chars = 1 + zeros + (suffix >= 0 ? 1 : 0);
            const float left = tx - 0.5 * (4.0 * float(chars) - 1.0) * u;
            const vec2 q = (p - vec2(left, 11.0 * u)) / u;
            if (q.x >= 0.0 && q.y >= 0.0 && q.y < 5.0 && q.x < 4.0 * float(chars)) {
                const int c = int(q.x) / 4;
                const ivec2 cell = ivec2(int(q.x) - c * 4, int(q.y));
                const int glyph = c == 0 ? 1 : (c <= zeros ? 0 : suffix);
                if (cell.x < 3 && glyphBit(glyph, ivec2(cell.x, 4 - cell.y))) {
                    color = vec3(1.0);
                }
            }
        }
    }
    FragColor = vec4(color, 1.0);
}
