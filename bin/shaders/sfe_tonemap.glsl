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

// What the lens spreads round what is bright: the bloom close by, the glow wide round it.
vec3 sfeGlow(vec2 uv) {
    vec3 glow = vec3(0.0);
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
