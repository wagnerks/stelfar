#ifndef SFE_SKY_COVER_RAYS_GLSL
#define SFE_SKY_COVER_RAYS_GLSL
// Which of the rays SkyCoverRaysPass walked (sky_cover_rays.fs: every second pixel each way, texel t out of the pixel 2t)
// a full-size pixel weighs, and how much, for the lighting (deferred_shading.fs) and for the pass's own marking of the
// pixels that walk their own (sky_cover_mark.fs): one rule for both, so a pixel is weighed exactly where it was not
// walked. The includer declares `sceneDepth` (the scene's depth, sampler2D) and `matrices` (SharedMatrices) first.

// The texels round a pixel weigh by how far, in metres, their rays start from where its own would, over this: the rays
// rise from the lift up and are read off a map of an eighth of a metre a texel, so rays out of points a few tens of
// centimetres apart find the same -- a blade and the ground just behind it alike, where a tolerance in depth took the
// blade for another surface wherever it stood out.
const float kSfeSkyCoverApart = 0.5;
// The weight of a texel twice kSfeSkyCoverApart off, exp(-4): a pixel none of whose texels weighs as much walks its own rays
// (a needle's edge before a far crown or the sky: rays out of another place find another place's sky).
const float kSfeSkyCoverOwnWalk = 0.0183;

// The (up to) four texels `pixel` lies between, `texels`, and what each weighs, `around`: those it does not lie between,
// and those that walked nothing (the sky), none.
void sfeSkyCoverAround(ivec2 pixel, out ivec2 texels[4], out float around[4]) {
    const ivec2 size = textureSize(sceneDepth, 0);
    const vec2 texelFull = 1.0 / vec2(size);
    const ivec2 most = max(size / 2 - 1, ivec2(0));
    const ivec2 i0 = pixel / 2;
    const ivec2 odd = pixel - i0 * 2;
    bool sky;
    const vec3 here = sfeSceneViewPosition(sceneDepth, (vec2(pixel) + 0.5) * texelFull, matrices.invProjection, sky);
    for (int k = 0; k < 4; ++k) {
        const ivec2 side = ivec2(k & 1, k >> 1);
        texels[k] = min(i0 + side, most);
        bool tSky;
        const vec3 there = sfeSceneViewPosition(sceneDepth, (vec2(texels[k] * 2) + 0.5) * texelFull, matrices.invProjection, tSky);
        const float apart = distance(there, here) / kSfeSkyCoverApart;
        around[k] = !tSky && side.x <= odd.x && side.y <= odd.y ? exp(-apart * apart) : 0.0;
    }
}
#endif
