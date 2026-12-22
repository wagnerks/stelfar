#ifndef SFE_SUN_VISIBLE_GLSL
#define SFE_SUN_VISIBLE_GLSL
// How much of the sun reaches a point in the air, 0 to 1, by the shadow cascades: for what is drawn over the picture
// after it is lit (ParticleSpritePass's motes, an application's own specks). The includer declares `shadowMap` (a
// sampler2DArrayShadow) and `lightSpaceMatrices` (the cascades' matrices) first; `cascades` is how many there are, and
// `first` the first that holds every caster towards the sun (CsmFrame::firstWhole): one before it holds only what stands
// near it, and a point in it would see the sun through what stands further.
// The cascade is picked first and looked up once after: a lookup inside the loop is taken in flow that may part, which
// Direct3D 11's compiler can only take unrolled, and the loop's count is a uniform's.
float sfeSunVisible(vec3 world, int first, int cascades) {
    int found = -1;
    vec3 proj = vec3(0.0);
    for (int layer = max(first, 0); layer < cascades; ++layer) {
        vec4 ls = lightSpaceMatrices[layer] * vec4(world, 1.0);
        proj = ls.xyz / ls.w * 0.5 + 0.5;
        if (all(greaterThan(proj, vec3(0.0))) && all(lessThan(proj, vec3(1.0)))) {
            found = layer;
            break;
        }
    }
    float lit = texture(shadowMap, vec4(proj.xy, float(max(found, 0)), proj.z - 0.0005));
    return found >= 0 ? lit : 1.0;
}
#endif
