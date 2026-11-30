#version 450 core
#include "sfe.glsl"
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D sceneHdr;
layout(SFE_SET(0, 1)) uniform sampler2D historyColor;
layout(SFE_SET(0, 2)) uniform sampler2D sceneDepth; // 1 where nothing was drawn
// Where each pixel was last frame, written by the G-buffer from the previous pose and transform.
layout(SFE_SET(0, 3)) uniform sampler2D velocity;

layout(SFE_SET(0, 15), std140) uniform PushConstants {
    mat4 prevPV;
    mat4 curPV;
    vec2 resolution;
    float blend;
    int reset;
    mat4 skyBefore; // from this frame's far plane to last frame's screen, by the camera's turn alone (TAAPass.cpp)
    vec4 jitter;    // xy: this frame's jitter in the render's pixels (a point at uv u drawn at u + jitter / its size)
} params;

// The clamp works in YCoCg because the interesting axis is brightness: a neighbourhood box in RGB is a
// cube around three correlated channels and ends up far larger than the colours actually present, so a
// stale history survives inside it. Separating luma from two chroma axes makes the box tight where it
// matters and loose where the eye does not look.
vec3 rgbToYCoCg(vec3 c) {
    return vec3(0.25 * c.r + 0.5 * c.g + 0.25 * c.b,
                0.5 * c.r - 0.5 * c.b,
               -0.25 * c.r + 0.5 * c.g - 0.25 * c.b);
}

vec3 yCoCgToRgb(vec3 c) {
    return vec3(c.x + c.y - c.z, c.x + c.z, c.x - c.y - c.z);
}

// Pulls the history to the edge of the box along the line towards the neighbourhood mean, instead of
// clamping each channel on its own. A per-channel clamp invents a colour that is in none of the taps.
vec3 clipToBox(vec3 history, vec3 boxMin, vec3 boxMax) {
    vec3 centre = 0.5 * (boxMax + boxMin);
    vec3 extent = 0.5 * (boxMax - boxMin) + 1e-5;
    vec3 offset = history - centre;
    vec3 units = abs(offset / extent);
    float worst = max(units.x, max(units.y, units.z));
    return worst > 1.0 ? centre + offset / worst : history;
}

// Bilinear resampling of the history loses a little sharpness every frame, and after a few dozen frames
// of a moving camera the accumulated image is visibly softer than the one being fed in. Catmull-Rom
// costs a handful of taps and keeps it.
vec3 sampleHistory(vec2 uv, vec2 texSize) {
    vec2 samplePos = uv * texSize;
    vec2 centre = floor(samplePos - 0.5) + 0.5;
    vec2 f = samplePos - centre;

    vec2 w0 = f * (-0.5 + f * (1.0 - 0.5 * f));
    vec2 w1 = 1.0 + f * f * (-2.5 + 1.5 * f);
    vec2 w2 = f * (0.5 + f * (2.0 - 1.5 * f));
    vec2 w3 = f * f * (-0.5 + 0.5 * f);

    // The middle two taps are folded into one bilinear fetch placed between them, which is what makes
    // this nine weights but five lookups.
    vec2 w12 = w1 + w2;
    vec2 uv0 = (centre - 1.0) / texSize;
    vec2 uv12 = (centre + w2 / w12) / texSize;
    vec2 uv3 = (centre + 2.0) / texSize;

    vec3 result = vec3(0.0);
    float weight = 0.0;
    result += texture(historyColor, vec2(uv12.x, uv0.y)).rgb * (w12.x * w0.y);
    weight += w12.x * w0.y;
    result += texture(historyColor, vec2(uv0.x, uv12.y)).rgb * (w0.x * w12.y);
    weight += w0.x * w12.y;
    result += texture(historyColor, vec2(uv12.x, uv12.y)).rgb * (w12.x * w12.y);
    weight += w12.x * w12.y;
    result += texture(historyColor, vec2(uv3.x, uv12.y)).rgb * (w3.x * w12.y);
    weight += w3.x * w12.y;
    result += texture(historyColor, vec2(uv12.x, uv3.y)).rgb * (w12.x * w3.y);
    weight += w12.x * w3.y;
    // The kernel has negative lobes, so it can undershoot into black on a hard edge; the box clip below
    // catches the rest, but nothing here may go negative before it.
    return max(result / max(weight, 1e-5), vec3(0.0));
}

#ifdef SFE_TAA_UP
// The g-buffer's own depth (reversed: the further, the smaller), for the depth at the picture's size.
layout(SFE_SET(0, 4)) uniform sampler2D gbufferDepth;

// Where the resolve draws the render up to a larger picture (TAAPass, ViewportData::postW): each render pixel a sample of
// the scene at its own place, by this frame's jitter. A pixel of the picture gathers the 3 x 3 render pixels round where it
// is drawn in the render, each by how near its sample lies, and the history at the picture's size carries the rest. This
// frame counts for as much of a pixel as its nearest sample lies near it: over the jitter's round (RenderSystem: 8 phases
// for each render pixel's worth of picture pixels) one lands near every pixel of the picture.
void resolveUp() {
    vec2 renderSize = vec2(textureSize(sceneHdr, 0));
    vec2 outSize = vec2(textureSize(historyColor, 0));
    vec2 u = TexCoords;
    // In the render's pixels, where the point seen at u was drawn, its centres at whole numbers.
    vec2 at = u * renderSize + params.jitter.xy - 0.5;
    ivec2 base = ivec2(floor(at + 0.5));
    ivec2 most = ivec2(renderSize) - 1;
    ivec2 centre = clamp(base, ivec2(0), most);
    // What is drawn over the picture after this is tested against the scene where the render drew it.
    gl_FragDepth = texelFetch(gbufferDepth, centre, 0).r;

    vec3 sum = vec3(0.0);
    float weights = 0.0;
    vec3 m1 = vec3(0.0);
    vec3 m2 = vec3(0.0);
    float nearest = 1e9;
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            ivec2 t = base + ivec2(x, y);
            vec3 c = texelFetch(sceneHdr, clamp(t, ivec2(0), most), 0).rgb;
            // How far its sample lies from u, in render pixels.
            vec2 d = vec2(t) - at;
            float dd = dot(d, d);
            nearest = min(nearest, dd);
            // A render pixel or so wide (Blackman-Harris's width, as a Gaussian), each by its inverse brightness, so one
            // bright sample does not spread over its neighbours.
            float w = exp(-2.29 * dd) / (1.0 + sfeLuma(c));
            sum += c * w;
            weights += w;
            vec3 c3 = rgbToYCoCg(c);
            m1 += c3;
            m2 += c3 * c3;
        }
    }
    vec3 current = sum / max(weights, 1e-6);
    if (params.reset != 0) {
        FragColor = vec4(current, 1.0);
        return;
    }

    // As at the render's own size (main, below): the surface's own motion, the sky by the camera's turn.
    vec2 prevUV = u;
    if (texelFetch(sceneDepth, centre, 0).r < 1.0) {
        prevUV = u - texelFetch(velocity, centre, 0).xy;
    }
    else {
        vec4 was = params.skyBefore * vec4(u * 2.0 - 1.0, 1.0, 1.0);
        if (was.w > 1e-6) {
            prevUV = was.xy / was.w * 0.5 + 0.5;
        }
    }
    if (prevUV.x < 0.0 || prevUV.x > 1.0 || prevUV.y < 0.0 || prevUV.y > 1.0) {
        FragColor = vec4(current, 1.0);
        return;
    }

    const float kInvTaps = 1.0 / 9.0;
    vec3 mu = m1 * kInvTaps;
    vec3 sigma = sqrt(max(m2 * kInvTaps - mu * mu, vec3(0.0)));
    const float kGamma = 1.25;
    vec3 history = rgbToYCoCg(sampleHistory(prevUV, outSize));
    history = clipToBox(history, mu - kGamma * sigma, mu + kGamma * sigma);
    history = yCoCgToRgb(history);

    // The nearest sample's distance in the picture's pixels: at its centre this frame takes as much as all of its render
    // pixel's picture pixels' share (the history blend's rest times how many there are to one), far off next to nothing.
    vec2 scale = outSize / renderSize;
    float apart = nearest * scale.x * scale.y;
    float restW = 1.0 - params.blend;
    // No more of this frame for motion, as at the render's own size: drawn up, this frame alone is a coarser picture, and
    // a moving camera then showed the render's pixels as steps along every edge. The clip above keeps the history honest.
    float currentW = min(restW * scale.x * scale.y * exp(-2.29 * apart), 1.0);

    float currentWeight = currentW / (1.0 + sfeLuma(current));
    float historyWeight = (1.0 - currentW) / (1.0 + sfeLuma(history));
    vec3 color = (current * currentWeight + history * historyWeight) / max(currentWeight + historyWeight, 1e-5);
    FragColor = vec4(color, 1.0);
}
#endif

void main() {
#ifdef SFE_TAA_UP
    resolveUp();
    return;
#endif
    vec2 texel = 1.0 / vec2(textureSize(sceneHdr, 0));
    vec3 current = texture(sceneHdr, TexCoords).rgb;
    if (params.reset != 0) {
        FragColor = vec4(current, 1.0);
        return;
    }

    // The G-buffer's motion vector: it follows the surface itself, so a skinned character's history comes from
    // where that pixel of it was, not from the background it moved over -- which is what smeared a trail behind
    // every animated model. Both clip positions behind it are unjittered, so a still surface gives exactly zero.
    // Where nothing was drawn (the sky) there is no motion vector: it is far enough that only the camera's turn moves it
    // on the screen, so its history is where its point on the far plane was on last frame's screen. Taken from the
    // same place on the screen, a turning or swaying camera laid last frame's sky over this one's, the clamp below
    // cutting it back unevenly: the clouds' crisp edges shook.
    vec2 prevUV = TexCoords;
    if (texture(sceneDepth, TexCoords).r < 1.0) {
        prevUV = TexCoords - texture(velocity, TexCoords).xy;
    }
    else {
        // The far plane is z 1 in these matrices' space (depth * 2 - 1, as sfeScenePosition has it): at z 0 it was a point
        // a step before the eye, and walking dragged the sky's history across the screen and the trees' leaves with it.
        // By the camera's turn alone (skyBefore): inverted here with the eye's place in it, the rounding shook it as one walked.
        vec4 was = params.skyBefore * vec4(TexCoords * 2.0 - 1.0, 1.0, 1.0);
        if (was.w > 1e-6) {
            prevUV = was.xy / was.w * 0.5 + 0.5;
        }
    }

    if (prevUV.x < 0.0 || prevUV.x > 1.0 || prevUV.y < 0.0 || prevUV.y > 1.0) {
        FragColor = vec4(current, 1.0);
        return;
    }

    // Mean and deviation of the neighbourhood rather than its extremes: one bright sub-pixel sample --
    // a thin sword edge, a specular glint -- used to stretch the box far enough to let a whole frame of
    // aliasing through, which is what made distant characters crawl.
    vec3 m1 = vec3(0.0);
    vec3 m2 = vec3(0.0);
    for (int y = -1; y <= 1; ++y) {
        for (int x = -1; x <= 1; ++x) {
            // The centre is `current` already.
            vec3 c = rgbToYCoCg(x == 0 && y == 0 ? current : texture(sceneHdr, TexCoords + vec2(x, y) * texel).rgb);
            m1 += c;
            m2 += c * c;
        }
    }
    const float kInvTaps = 1.0 / 9.0;
    vec3 mu = m1 * kInvTaps;
    vec3 sigma = sqrt(max(m2 * kInvTaps - mu * mu, vec3(0.0)));
    // 1.25 deviations: wide enough that a surface with real texture keeps its history, tight enough that
    // the frame behind a moving silhouette is rejected instead of ghosting.
    const float kGamma = 1.25;
    vec3 history = rgbToYCoCg(sampleHistory(prevUV, vec2(textureSize(sceneHdr, 0))));
    history = clipToBox(history, mu - kGamma * sigma, mu + kGamma * sigma);
    history = yCoCgToRgb(history);

    // A true velocity now, zero for a still camera, so it needs no slack for the jitter offset.
    float motion = length((TexCoords - prevUV) * vec2(textureSize(sceneHdr, 0)));
    // max() keeps the ramp pointing the right way: a blend at or above 0.72 would otherwise make
    // the two ends meet and collapse this into a constant, silently disabling the motion response.
    // Local contrast used to push this up as well, back when the history could only be reprojected by the
    // camera: it hid the ghosting on detailed models, at the price of keeping 28% of every jittered frame
    // on them forever, which is a visible crawl. The motion vectors do that job properly now.
    float restW = 1.0 - params.blend;
    float currentW = mix(restW, max(restW, 0.28), clamp(motion * 0.08, 0.0, 1.0));

    // Weighted by inverse luminance, so a bright pixel counts for less than a dark one in the average.
    // A firefly -- one sample that caught a highlight this frame -- is what the eye reads as sparkle, and
    // this is what stops it from dragging the result up and then letting it fall back next frame.
    float currentWeight = currentW / (1.0 + sfeLuma(current));
    float historyWeight = (1.0 - currentW) / (1.0 + sfeLuma(history));
    vec3 color = (current * currentWeight + history * historyWeight) / max(currentWeight + historyWeight, 1e-5);
    FragColor = vec4(color, 1.0);
}
