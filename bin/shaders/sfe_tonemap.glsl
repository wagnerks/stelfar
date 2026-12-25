#ifndef SFE_TONEMAP_GLSL
#define SFE_TONEMAP_GLSL
// The tonemap post.fs and post_tonemap.fs share: the frame and its bloom to display colour. Include sfe_post.glsl first.
layout(SFE_SET(0, 0)) uniform sampler2D inputTexture;
layout(SFE_SET(0, 1)) uniform sampler2D bloomColor;
layout(SFE_SET(0, 4)) uniform sampler2D glowColor; // the wide glow (glow_up.fs)
// r the log luminance the eye has adapted to, g how much of the sun is in sight; see luminance_adapt.fs.
layout(SFE_SET(0, 2)) uniform sampler2D adaptation;

#include "sfe_agx.glsl"
#include "sfe_user_grade.glsl"

// The grade, in AgX's own space, then back to display: contrast as a power around the middle, the application's own
// (sfeUserGrade), saturation around the luminance.
vec3 agxToDisplay(vec3 color) {
    color = pow(max(color, vec3(0.0)), vec3(params.contrast));
    float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
    float saturation = params.saturation;
    sfeUserGrade(luma, color, saturation);
    color = luma + saturation * (max(color, vec3(0.0)) - luma);
    // AgX's inverse gives display-encoded values already.
    return agxDisplay(color);
}

float exposureScale() {
    if (params.autoExposure < 0.5) {
        return 1.0;
    }
    return sfeEyeExposure(texture(adaptation, vec2(0.5)));
}

// `gain` the white balance times the exposure: the same for every pixel and every tap, so worked out once.
vec3 mapColor(vec3 hdr, vec3 gain) {
    return agxToDisplay(agx(hdr * gain));
}

// White balance and exposure, the same for every pixel of a frame.
vec3 sfeToneGain() {
    return sfeWarmth(params.warmth) * params.exposure * exposureScale();
}

// What the eye spreads over the picture of a light that shines into it (params.seen): a veil round the way to it, dying away by the square of
// the angle, its source in the picture or past its edge. Of the light itself, before the exposure: it blinds an eye used to the dark, and
// is a faint haze once the eye is used to it.
vec3 sfeVeil(vec2 uv) {
    if (params.seen.z <= 0.0) {
        return vec3(0.0);
    }
    const vec3 ray = normalize(vec3((uv * 2.0 - 1.0) * params.extra.yz, -1.0));
    vec3 veil = vec3(0.0);
    for (int i = 0; i < kSfeSeenLights; ++i) {
        const float off = 2.0 * (1.0 - dot(ray, params.seenWay[i].xyz)); // the angle squared, near enough
        veil += params.seenLight[i].rgb / (1.0 + off * params.seen.w);
    }
    return veil * params.seen.z;
}

// What the lens and the eye spread round what is bright: the bloom close by, the glow wide round it, the veil.
vec3 sfeGlow(vec2 uv) {
    vec3 glow = sfeVeil(uv);
    if (params.bloomStrength != 0.0) {
        glow += texture(bloomColor, uv).rgb * params.bloomStrength;
    }
    if (params.glow.x != 0.0) {
        glow += texture(glowColor, uv).rgb * params.glow.x;
    }
    return glow;
}

vec3 tonemapped(vec2 uv, vec3 gain) {
    vec3 hdr = texture(inputTexture, uv).rgb + sfeGlow(uv);
    return mapColor(hdr, gain);
}

#endif
