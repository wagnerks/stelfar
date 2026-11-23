#ifndef SFE_LIMBS_GLSL
#define SFE_LIMBS_GLSL
// How one limb of a plant moves in the wind -- a trunk, a branch, a twig, a sprig of leaves -- about the pivot it hangs
// from (renderModule/Limbs.h): one text for the vertex shaders (sfe_wind.glsl walks a vertex's limb and its holders down
// to the ground) and for C++ (renderModule/LimbRule.h), whose tests try it. So it is written in what GLSL and C++ share:
// float and vec3 (its three-number constructor, .x .y .z, + - and * by a float), dot, cross, sqrt, sin, cos, pow, clamp,
// f-suffixed literals, no swizzles, no out parameters and no includes; every function SFE_LIMB_FN, which C++ makes inline.
#ifndef SFE_LIMB_FN
#define SFE_LIMB_FN
#endif

// Metres a second a limb's lean is given at (the tree converter's WIND_REF): in another wind it leans as the square of
// that wind's speed over this, the drag's.
const float kSfeLimbWindRef = 10.0f;

// The share of its turn a point of a limb takes at `along` of its length from its pivot (0..1, kept there), the limb
// sagging as u^bend along it (the converter's, fitted to its beam): u^(bend - 1), so the point goes aside u^bend of its
// tip -- a tapering trunk bends near all in its thin top and stands below. (By a uniform beam's u (2 - u) for all, a
// trunk swayed from its foot, a sapling whole.)
SFE_LIMB_FN float sfeLimbShare(float along, float bend) {
    float u = clamp(along, 1e-6f, 1.0f);
    return pow(u, clamp(bend - 1.0f, 0.0f, 16.0f));
}

// How far a limb leans under a push that would lean it `push` radians if it faced the wind bent as it does upright: a
// bent limb faces the wind with less of itself and is bent by less of what presses on that, cos^2 of its lean, so it
// leans to lean = push cos^2(lean) -- here in closed form, within 5%, lying at 75 degrees at the most. (A linear beam
// laid a thin birch's top flat in a strong wind.)
SFE_LIMB_FN float sfeLimbBent(float push) {
    return push / pow(1.0f + 0.718f * pow(push, 1.21f), 1.0f / 1.21f);
}

// A limb's turns at `seconds`, in radians: x how far it leans with the wind, y across it, z how far a sprig turns about
// its own stalk. Its push is `give` (the converter's, at kSfeLimbWindRef) times the square of the wind's speed over that
// (`speed`), pressed by the gust there (`gust`, 0..1), and swings about that by `swing` of it at its own beat `hz`,
// across the wind by a little less at a beat a little off -- so less than 1 never past upright, against the wind (a
// swing of the whole push, a lull bent the trees back over); it leans as far as that push bends it (sfeLimbBent), the
// bend gone by where it bends: its tip's slope, `bend` times its lean as it sags as u^bend, is what faces the wind less
// (by its lean from the pivot, a thin top turned about the foot of its trunk swung metres aside). A sprig's turn is its
// `flutter` times the speed, at its own quicker beat `flutterHz`, not quite even. `phase` (0..1) its own, so no two
// limbs swing as one.
SFE_LIMB_FN vec3 sfeLimbAngles(float give, float hz, float flutter, float flutterHz, float phase, float speed, float gust, float swing, float seconds, float bend) {
    float beat = 6.2831853f * (hz * seconds + phase);
    float lean = give * speed * speed * gust;
    float shiver = 6.2831853f * (flutterHz * seconds + phase * 1.7f);
    float along = lean * (1.0f + swing * sin(beat));
    float across = lean * swing * 0.6f * sin(0.83f * beat + 2.1f);
    float slope = sqrt(along * along + across * across) * clamp(bend, 1.0f, 16.0f);
    float bent = slope > 1e-6f ? sfeLimbBent(slope) / slope : 1.0f;
    return vec3(along * bent, across * bent,
                flutter * speed * (0.75f * sin(shiver) + 0.25f * sin(2.3f * shiver + 1.3f)));
}

// `v` turned by `angle` times the length of `axis` about it (Rodrigues): an axis as long as the share of a turn it takes.
SFE_LIMB_FN vec3 sfeLimbTurnAbout(vec3 v, vec3 axis, float angle) {
    float size = sqrt(dot(axis, axis));
    if (size < 1e-6f) {
        return v;
    }
    vec3 k = axis * (1.0f / size);
    float a = angle * size;
    float c = cos(a);
    float s = sin(a);
    return v * c + cross(k, v) * s + k * (dot(k, v) * (1.0f - c));
}

// `v` -- a point less the limb's pivot, or a direction -- as the limb turns it at `share` of its `angles`: about its own
// axis `dir` (unit, pivot to tip) by the twist, then about dir x across and dir x along, the turns that carry its tip
// across the wind and with it (`along` the unit way the wind blows, `across` square to it and level), each by as much as
// the limb stands square to that way: one lying along the wind is pushed lengthwise and does not bend.
SFE_LIMB_FN vec3 sfeLimbTurn(vec3 v, vec3 dir, vec3 along, vec3 across, vec3 angles, float share) {
    vec3 t = sfeLimbTurnAbout(v, dir, angles.z * share);
    t = sfeLimbTurnAbout(t, cross(dir, across), angles.y * share);
    return sfeLimbTurnAbout(t, cross(dir, along), angles.x * share);
}
#endif
