#version 450 core
// The sky's clouds marched through their layer (sfe_clouds.glsl), for SkyPass: a quarter of the sky's pixels a frame, in
// turn (a 2 x 2 block's one), each a ray begun a little further along its first step every time; the others, and what
// each new march is laid over, last frame's clouds turned with the camera (clouds being far, by the direction alone). A
// pixel some surface covers is left out: alpha below 0, none there.
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 15), std140) uniform SkyBlock {
    SFE_SKY_PARAMS
} sky;

// Mirrors CloudFrame in SkyPass.cpp. std140.
layout(SFE_SET(0, 16), std140) uniform CloudFrame {
    mat4 viewProjBefore; // last frame's: where a direction was on its screen
    vec4 frame;          // x the frame's number, y 1 to start over, zw the target's size in pixels
} march;

layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
layout(SFE_SET(0, 23)) uniform sampler3D cloudShape;
layout(SFE_SET(0, 24)) uniform sampler3D cloudDetail;
layout(SFE_SET(0, 25)) uniform sampler2D cloudWeather;
layout(SFE_SET(0, 26)) uniform sampler2D before;
layout(SFE_SET(0, 27)) uniform sampler2D sceneDepth;

// Last frame's clouds at `uv`, from the four texels round it that had any (a pixel a surface covered had none);
// alpha below 0 where none of them had, or `uv` is off its screen.
vec4 sfeCloudsBefore(vec2 uv, vec2 size) {
    if (any(lessThan(uv, vec2(0.0))) || any(greaterThan(uv, vec2(1.0)))) {
        return vec4(0.0, 0.0, 0.0, -1.0);
    }
    vec2 st = uv * size - 0.5;
    ivec2 i = ivec2(floor(st));
    vec2 f = st - vec2(i);
    ivec2 last = ivec2(size) - 1;
    vec4 sum = vec4(0.0);
    float weight = 0.0;
    for (int k = 0; k < 4; ++k) {
        ivec2 o = ivec2(k & 1, k >> 1);
        vec4 texel = texelFetch(before, clamp(i + o, ivec2(0), last), 0);
        float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
        if (texel.a >= 0.0) {
            sum += texel * w;
            weight += w;
        }
    }
    return weight > 0.3 ? sum / weight : vec4(0.0, 0.0, 0.0, -1.0);
}

void main() {
    ivec2 px = ivec2(gl_FragCoord.xy);
    // The scene's depth, 1 where nothing was drawn (SceneDepthPass).
    if (texelFetch(sceneDepth, px, 0).r < 1.0) {
        FragColor = vec4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    vec4 far = sky.invViewProj * vec4(vNdc, 0.5, 1.0);
    vec3 dir = normalize(far.xyz / far.w - sky.cameraPos.xyz);

    vec4 kept = vec4(0.0, 0.0, 0.0, -1.0);
    vec4 was = march.viewProjBefore * vec4(dir, 0.0);
    if (march.frame.y < 0.5 && was.w > 1e-6) {
        kept = sfeCloudsBefore(was.xy / was.w * 0.5 + 0.5, march.frame.zw);
    }
    uint frame = uint(march.frame.x);
    // Which of a 2 x 2 block is marched this frame: the four in an order that puts the next one across from the last.
    const int kOrder[4] = int[](0, 3, 1, 2);
    bool due = ((px.x & 1) + 2 * (px.y & 1)) == kOrder[frame & 3u];
    if (!due && kept.a >= 0.0) {
        FragColor = kept;
        return;
    }

    float coverage = sky.toSun.w;
    SfeSkyColours colours = sfeSkyColours(skyLut, dir, sky.toSun.xyz, sky.cameraPos.w, coverage, sky.paint);
    SfeCloudTones tones = sfeCloudTones(colours, sky.toSun.xyz, sky.sunColor.rgb, sky.cameraPos.w, sky.paint);
    SfeCloudLayer layer = sfeCloudLayer(sky.cameraPos.xyz, coverage, sky.paint[12].w, colours.deck, sfeCloudDrift(sky.wind, sky.sunColor.w), sky.clouds);
    vec3 skyColour = mix(colours.horizon, colours.zenith, pow(smoothstep(-0.02, sky.paint[5].w, dir.y), 0.8));
    float jitter = sfeInterleavedGradientNoise(gl_FragCoord.xy * 0.5, frame >> 2u);
    vec4 now = sfeCloudMarch(cloudShape, cloudDetail, cloudWeather, dir, jitter, int(sky.clouds[5].x + 0.5), true, layer, tones, skyColour, sky.clouds);
    FragColor = kept.a >= 0.0 ? mix(kept, now, sky.clouds[5].z) : now;
}
