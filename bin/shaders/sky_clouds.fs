#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
#include "sfe_sky_clouds.glsl"
// The clouds alone, into their own target a few times smaller than the picture (SkyPass): rgb their colour as much as
// they hide the sky behind (premultiplied), a how much; atmosphere.fs lays them over the sky. Of each block of the target
// (target.z texels each way) one texel is marched a frame, another each frame in turn (carry.zw; sky_clouds_march.fs,
// side by side in a target of their own), and the others carried over from the target as it was a frame ago
// (cloudsBefore), from where the clouds seen there were then. The march fixed in the world (sfeCloudMarch), a texel at most
// a block's texels less one frames old is what the march would give now as near as the clouds drift in that time: under
// a texel. A texel with nothing to carry over filled from this frame's marched texels round it.
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;

// The clouds' target as it was a frame ago.
layout(SFE_SET(0, 28)) uniform sampler2D cloudsBefore;
// This frame's march: a two by two a block, its four texels alike (sky_clouds_march.fs).
layout(SFE_SET(0, 29)) uniform sampler2D cloudsMarched;

// How far along `dir` the clouds seen there are, roughly: halfway through where it crosses their layer as fair weather
// has it (from their bases up their thickness); below 0 where it does not.
float sfeCloudsDepth(vec3 dir) {
    SfeCloudLayer layer;
    layer.eye = sky.cameraPos.xyz;
    layer.base = sky.clouds[0].x;
    layer.height = sky.clouds[0].y;
    vec2 span = sfeCloudSpan(layer, dir, sky.clouds[2].w);
    return span.y > span.x ? 0.5 * (span.x + span.y) : -1.0;
}

void main() {
    ivec2 texel = ivec2(gl_FragCoord.xy);
    int side = sky.target.z;
    ivec2 block = texel / side;
    if (all(equal(texel - block * side, sky.carry.zw))) {
        FragColor = texelFetch(cloudsMarched, block * 2, 0);
        return;
    }
    if (!sfeSkyShows(texel)) {
        FragColor = vec4(0.0, 0.0, 0.0, -1.0);
        return;
    }
    if (sky.carry.x != 0) {
        // Carried over from where the clouds seen here were a frame ago: where the eye was then, they as far off along
        // this way as their layer is (sfeCloudsDepth), by the camera's turn then; read smoothly, but of the four texels
        // mixed only those with clouds (none marked: nothing marched there, no sky shown). Far ones, or by the direction
        // alone, as the eye's step is nothing to them.
        vec3 dir = sfeCloudsToward(vec2(texel) + 0.5);
        float depth = sfeCloudsDepth(dir);
        vec3 seenFrom = depth > 0.0 ? dir * depth + sky.moved.xyz : dir;
        vec4 then = sky.turnBefore * vec4(seenFrom, 1.0);
        vec2 uv = then.xy / then.w * 0.5 + 0.5;
        if (then.w > 0.0 && all(greaterThanEqual(uv, vec2(0.0))) && all(lessThanEqual(uv, vec2(1.0)))) {
            vec2 at = uv * vec2(sky.target.xy) - 0.5;
            vec2 low = floor(at);
            vec2 f = at - low;
            // Read between the four's middles, so the four read are the ones the weights are for.
            vec2 between = (low + 1.0) / vec2(sky.target.xy);
            vec4 had = textureGather(cloudsBefore, between, 3);
            vec4 weight = vec4((1.0 - f.x) * f.y, f.x * f.y, f.x * (1.0 - f.y), (1.0 - f.x) * (1.0 - f.y)) * step(0.0, had);
            float sum = weight.x + weight.y + weight.z + weight.w;
            if (sum > 0.0) {
                FragColor = vec4(dot(weight, textureGather(cloudsBefore, between, 0)), dot(weight, textureGather(cloudsBefore, between, 1)),
                                 dot(weight, textureGather(cloudsBefore, between, 2)), dot(weight, had)) / sum;
                return;
            }
        }
    }
    // Nothing to carry over (come into the picture, into sight past what hid it, or no frame before): from this frame's
    // marched texels round it, one a block, read smoothly between them as a target a block's side smaller would be, till
    // this texel's own turn. Only those with clouds (none marked: the sky showing in none of their pixels).
    ivec2 blocks = textureSize(cloudsMarched, 0) / 2;
    vec2 between = vec2(texel - sky.carry.zw) / float(side);
    ivec2 low = ivec2(floor(between));
    vec2 f = between - vec2(low);
    vec4 sum = vec4(0.0);
    float weights = 0.0;
    for (int y = 0; y < 2; ++y) {
        for (int x = 0; x < 2; ++x) {
            ivec2 at = low + ivec2(x, y);
            float weight = (x == 0 ? 1.0 - f.x : f.x) * (y == 0 ? 1.0 - f.y : f.y);
            if (weight <= 0.0 || any(lessThan(at, ivec2(0))) || any(greaterThanEqual(at, blocks))) {
                continue;
            }
            vec4 marched = texelFetch(cloudsMarched, at * 2, 0);
            if (marched.a >= 0.0) {
                sum += weight * marched;
                weights += weight;
            }
        }
    }
    FragColor = weights > 0.0 ? sum / weights : vec4(0.0);
}
