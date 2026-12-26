#version 450 core
#include "sfe.glsl"
#include "sfe_post.glsl"
#include "sfe_agx.glsl"
// What the eye is used to, one texel carried from frame to frame: r the log luminance it has adapted to, easing
// towards the frame's (or its bright places', params.pupil.y) and that of the lights that shine into it (params.seen), to more light and to less each at its own
// speed; g how much of the sun is in sight, for the lens flare, eased as well so a sun passing behind leaves does not
// flicker it; b what the eye leaves of the exposure for what stands over it (sky_cover_eye.fs), eased as r is, so walking
// under a wood the eye darkens with it; a what the pupil lets in over what it would once used to the light.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D frameLuminance; // 1x1, luminance_log.fs's
layout(SFE_SET(0, 1)) uniform sampler2D previous;       // 1x1, this shader's last output
layout(SFE_SET(0, 2)) uniform sampler2D sceneDepth;  // 1 where the sky is
layout(SFE_SET(0, 3)) uniform sampler2D eyeCover;    // r: SkyCoverPass's for the eye, white without one

void main() {
    vec4 before = texture(previous, vec2(0.5));
    // The frame's mean brightness, or a share of its bright places' where they are that much brighter than the rest: by day
    // the mean leads, and a lit face in the dark, a fire, is not burnt out by an eye used to the night round it.
    vec2 frame = texture(frameLuminance, vec2(0.5)).rg;
    float bright = max(exp(frame.r), params.pupil.y * sqrt(max(frame.g, 0.0)));
    // Used to no less light than it can make up for: else, long in the dark, it would first have to get back to where a lamp
    // changes anything.
    float current = clamp(log(bright + params.seen.x),
        log(kExposureKey / kExposureMost), log(kExposureKey / kExposureLeast));
    float follow = 1.0 - exp(-params.adaptSeconds * (current > before.r ? params.adaptSpeed : params.seen.y));
    float adapted = mix(before.r, current, clamp(follow, 0.0, 1.0));

    float visible = 0.0;
    vec2 sun = vec2(params.sunU, params.sunV);
    if (params.sunInFront > 0.5 && all(greaterThan(sun, vec2(0.0))) && all(lessThan(sun, vec2(1.0)))) {
        const int kTaps = 12;
        for (int i = 0; i < kTaps; ++i) {
            float angle = float(i) / float(kTaps) * 6.2831853;
            float radius = (i % 2 == 0) ? 0.004 : 0.009;
            vec2 at = sun + vec2(cos(angle) / params.aspect, sin(angle)) * radius;
            visible += texture(sceneDepth, at).r >= 1.0 ? 1.0 : 0.0;
        }
        visible /= float(kTaps);
    }
    float seen = mix(before.g, visible, clamp(1.0 - exp(-params.adaptSeconds * 12.0), 0.0, 1.0));
    float cover = mix(before.b, texture(eyeCover, vec2(0.5)).r, clamp(follow, 0.0, 1.0));
    FragColor = vec4(adapted, seen, cover, params.pupil.x);
}
