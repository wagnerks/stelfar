// Depth-aware reconstruction of the reduced-resolution shadowed medium.
layout(SFE_SET(0, 1)) uniform sampler2D volumeLight;
vec2 sfeVolumeLight(vec2 TexCoords, float rayLen) {
    ivec2 size = textureSize(volumeLight, 0);
    vec2 t = TexCoords * vec2(size) - 0.5;
    ivec2 base = ivec2(floor(t));
    vec2 f = t - vec2(base);

    // A tenth of the ray apart is the same surface: the ground far off, seen at a slant, is up to that much further at
    // the next texel up the screen, and haze along a ray that much longer or shorter looks no different. The texel whose
    // ray ends nearest to this one's is all there is where none is that near: a twig thinner than a texel.
    float tolerance = 0.1 * rayLen + 0.1;
    vec2 sum = vec2(0.0);
    float wsum = 0.0;
    vec2 nearest = vec2(0.0, 1.0);
    float nearestOff = 1e30;
    for (int y = 0; y <= 1; ++y) {
        float wy = y == 0 ? 1.0 - f.y : f.y;
        for (int x = 0; x <= 1; ++x) {
            vec3 texel = texelFetch(volumeLight, clamp(base + ivec2(x, y), ivec2(0), size - 1), 0).rgb;
            float off = abs(texel.b - rayLen) / tolerance;
            float w = wy * (x == 0 ? 1.0 - f.x : f.x) * exp(-off * off);
            sum += texel.rg * w;
            wsum += w;
            if (off < nearestOff) {
                nearestOff = off;
                nearest = texel.rg;
            }
        }
    }
    return wsum > 1e-4 ? sum / wsum : nearest;
}
