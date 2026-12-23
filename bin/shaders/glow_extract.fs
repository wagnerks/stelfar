#version 450 core
#include "sfe.glsl"
#include "sfe_post.glsl"
#include "sfe_agx.glsl"
// What is brighter than white in the picture as the eye sees it, by "Graphics/glow from" times, for the wide glow round it (FinalPass, "Graphics/glow"):
// the mean over each texel's footprint, 135 rows of them whatever the picture's size.
layout(location = 0) out vec4 FragColor;
layout(location = 0) in vec2 TexCoords;

layout(SFE_SET(0, 0)) uniform sampler2D inputTexture;
layout(SFE_SET(0, 2)) uniform sampler2D adaptation;

void main() {
    const vec2 footprint = vec2(dFdx(TexCoords.x), dFdy(TexCoords.y));
    const float exposed = params.exposure * (params.autoExposure < 0.5 ? 1.0 : sfeEyeExposure(textureLod(adaptation, vec2(0.5), 0.0)));
    const int kTaps = 8;
    vec3 sum = vec3(0.0);
    for (int y = 0; y < kTaps; ++y) {
        for (int x = 0; x < kTaps; ++x) {
            const vec2 at = TexCoords + ((vec2(x, y) + 0.5) / float(kTaps) - 0.5) * footprint;
            const vec3 light = max(textureLod(inputTexture, at, 0.0).rgb, vec3(0.0));
            const float seen = dot(light, vec3(0.2126, 0.7152, 0.0722)) * exposed;
            const float over = max(seen - params.glow.z, 0.0);
            sum += light * (over * over / (over + 0.6) / max(seen, 1e-4));
        }
    }
    FragColor = vec4(sum / float(kTaps * kTaps), 1.0);
}
