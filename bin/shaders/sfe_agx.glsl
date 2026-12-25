#ifndef SFE_AGX_GLSL
#define SFE_AGX_GLSL
// The arithmetic of the tonemap (sfe_tonemap.glsl) with nothing it reads, and the way back through it: the light a surface
// must give off to be seen on the finished picture as a given colour (sfeLightShownAs), for one that shows a picture of its
// own -- a lit screen, a sign.

// The luminance auto exposure brings a scene's log average to. Middle grey, set against how the lighting is scaled.
const float kExposureKey = 0.11;
// The least and the most the eye makes of what it sees: past them it is used to no more light and to no less.
const float kExposureLeast = 0.35;
const float kExposureMost = 8.0;
// The stops AgX's curve spans.
const float kAgxMinEv = -12.47393;
const float kAgxMaxEv = 4.026069;

// AgX (after Troy Sobotka's, in Benjamin Wrensch's fitted form): highlights desaturate towards white as they
// brighten instead of skewing hue, so a low sun stays gold rather than turning orange, and foliage keeps its greens.
vec3 agxContrast(vec3 x) {
    vec3 x2 = x * x;
    vec3 x4 = x2 * x2;
    return 15.5 * x4 * x2 - 40.14 * x4 * x + 31.96 * x4 - 6.868 * x2 * x + 0.4298 * x2 + 0.1191 * x - 0.00232;
}

vec3 agx(vec3 color) {
    const mat3 toAgx = mat3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                            0.0784335999999992, 0.878468636469772, 0.0784336,
                            0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    color = toAgx * max(color, vec3(1e-10));
    color = clamp(log2(color), kAgxMinEv, kAgxMaxEv);
    return agxContrast((color - kAgxMinEv) / (kAgxMaxEv - kAgxMinEv));
}

// AgX's own space back to display-encoded colour.
vec3 agxDisplay(vec3 color) {
    const mat3 fromAgx = mat3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                              -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                              -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    return clamp(fromAgx * color, 0.0, 1.0);
}

// What the exposure is multiplied by for the eye as adapted (`eye`, the picture the eye's adaptation is kept in:
// luminance_adapt.fs, FinalPass::kEye).
float sfeEyeExposure(vec4 eye) {
    // Under a roof, and under what stands over the eye, it makes up only part of the dark (b, SkyCoverPass::kEye).
    return clamp(kExposureKey / max(exp(eye.r), 1e-4) * eye.a, kExposureLeast, kExposureMost) * eye.b;
}
// Warmer takes blue out and adds red.
vec3 sfeWarmth(float warmth) {
    return vec3(1.0 + 0.12 * warmth, 1.0, 1.0 - 0.12 * warmth);
}

// The light, before the white balance and the exposure, that the tonemap shows as `display` (display-encoded, 0 to 1; its
// whites are out of any light's reach past some 0.97) at this contrast and saturation: divide it by the picture's gain
// (sfeWarmth * exposure * sfeEyeExposure). The application's own grade (sfeUserGrade) lies on it as on all of the scene.
vec3 sfeLightShownAs(vec3 display, float contrast, float saturation) {
    const mat3 intoAgx = mat3(0.842479062253094, 0.0423282422610123, 0.0423756549057051,
                              0.0784335999999992, 0.878468636469772, 0.0784336,
                              0.0792237451477643, 0.0791661274605434, 0.879142973793104);
    const mat3 outOfAgx = mat3(1.19687900512017, -0.0528968517574562, -0.0529716355144438,
                               -0.0980208811401368, 1.15190312990417, -0.0980434501171241,
                               -0.0990297440797205, -0.0989611768448433, 1.15107367264116);
    vec3 color = intoAgx * display;
    const float luma = dot(color, vec3(0.2126, 0.7152, 0.0722));
    color = luma + (color - luma) / max(saturation, 0.05);
    color = pow(max(color, vec3(0.0)), vec3(1.0 / max(contrast, 0.05)));
    // The curve rises all the way: back through it by halving.
    vec3 low = vec3(0.0);
    vec3 high = vec3(1.0);
    for (int step = 0; step < 14; ++step) {
        const vec3 middle = 0.5 * (low + high);
        const vec3 under = vec3(lessThan(agxContrast(middle), color));
        low = mix(low, middle, under);
        high = mix(middle, high, under);
    }
    return max(outOfAgx * exp2(0.5 * (low + high) * (kAgxMaxEv - kAgxMinEv) + kAgxMinEv), vec3(0.0));
}

#endif
