#ifndef SFE_LIMBS_GLSL
#define SFE_LIMBS_GLSL
// How one limb of a plant moves in the wind -- a trunk, a branch, a twig, a sprig of leaves -- about the pivot it hangs
// from (renderModule/Limbs.h): one text for the vertex shaders (sfe_wind.glsl walks a vertex's limb and its holders down
// to the ground) and for C++ (renderModule/LimbRule.h), whose tests try it. So it is written in what GLSL and C++ share:
// float and vec3 (its three-number constructor, .x .y .z, + - and * by a float), dot, cross, sqrt, inversesqrt, sin, cos,
// pow, clamp, max, abs, f-suffixed literals, no swizzles, no out parameters and no includes; every function SFE_LIMB_FN,
// which C++ makes inline.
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
    // sfeLimbBent(slope) / slope, as one power of the slope's square: no root, no division (none at all when it is 0).
    float stiff = clamp(bend, 1.0f, 16.0f);
    float slopeSquared = (along * along + across * across) * (stiff * stiff);
    float bent = pow(1.0f + 0.718f * pow(slopeSquared, 0.605f), -1.0f / 1.21f);
    return vec3(along * bent, across * bent,
                flutter * speed * (0.75f * sin(shiver) + 0.25f * sin(2.3f * shiver + 1.3f)));
}

// `v` turned by `angle` times the length of `axis` about it (Rodrigues): an axis as long as the share of a turn it takes.
// sfeLimbTurn turns as three of these in turn (the tests hold it to them).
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

// The product of two quaternions (av, aw)(bv, bw), each given as its vector and its number (the subset has no vec4):
// the product's vector, and its number.
SFE_LIMB_FN vec3 sfeLimbQuatVec(vec3 av, float aw, vec3 bv, float bw) {
    return bv * aw + av * bw + cross(av, bv);
}

SFE_LIMB_FN float sfeLimbQuatNum(vec3 av, float aw, vec3 bv, float bw) {
    return aw * bw - dot(av, bv);
}

// `v` -- a point less the limb's pivot, or a direction -- as the limb turns it at `share` of its `angles`: about its own
// axis `dir` (unit, pivot to tip) by the twist, then about dir x across and dir x along, the turns that carry its tip
// across the wind and with it (`along` the unit way the wind blows, `across` square to it and level), each by as much as
// the limb stands square to that way: one lying along the wind is pushed lengthwise and does not bend. The three turns
// made one unit quaternion (half of each angle) and `v` turned by it once; a shader turning a point and its normal
// works the quaternion out once for both. By turns at 4K in the forest, 2026-12-02, the leaves' G-buffer vertex work
// for the wind a third less than by the three turns one after another (sfeLimbTurnAbout).
SFE_LIMB_FN vec3 sfeLimbTurn(vec3 v, vec3 dir, vec3 along, vec3 across, vec3 angles, float share) {
    // About dir x across and dir x along each by its angle times its length (sfeLimbTurnAbout's rule), none when it
    // has none: the half angle times the axis over its length is then 0.
    vec3 tilt = cross(dir, across);
    vec3 lean = cross(dir, along);
    float tiltSquared = dot(tilt, tilt);
    float leanSquared = dot(lean, lean);
    float tiltOver = inversesqrt(max(tiltSquared, 1e-24f));
    float leanOver = inversesqrt(max(leanSquared, 1e-24f));
    float twistHalf = 0.5f * angles.z * share;
    float tiltHalf = 0.5f * angles.y * share * tiltSquared * tiltOver;
    float leanHalf = 0.5f * angles.x * share * leanSquared * leanOver;
    vec3 twistV = dir * sin(twistHalf);
    vec3 tiltV = tilt * (sin(tiltHalf) * tiltOver);
    vec3 leanV = lean * (sin(leanHalf) * leanOver);
    float twistW = cos(twistHalf);
    float tiltW = cos(tiltHalf);
    float leanW = cos(leanHalf);
    // The twist first, then across the wind, then with it.
    vec3 bothV = sfeLimbQuatVec(leanV, leanW, tiltV, tiltW);
    float bothW = sfeLimbQuatNum(leanV, leanW, tiltV, tiltW);
    vec3 q = sfeLimbQuatVec(bothV, bothW, twistV, twistW);
    float w = sfeLimbQuatNum(bothV, bothW, twistV, twistW);
    vec3 t = cross(q, v) * 2.0f;
    return v + t * w + cross(q, t);
}

// Limbs walked from a vertex's own to the ground at the most (the tree converter's LIMB_DEPTH).
const int kSfeLimbDepth = 8;

// How fast a gust's press changes at the most, a second: sfe_wind.glsl's sfeWindGust, 0.4 of two waves' product, they
// at 1.1 and 0.43 radians a second.
const float kSfeLimbGustRate = 0.612f;

// How fast a limb's turns go at the most, radians a second: x those of its lean, with the wind and across it, together;
// y its turn about its stalk. `give`, `hz`, `flutter`, `flutterHz`, `speed` and `swing` as sfeLimbAngles takes them. A
// lean changes with the gust (kSfeLimbGustRate, along the wind and 0.6 of its swing across) and with its swing (2 pi
// its beat; across, 0.6 of it at 0.83 the beat); bent, it turns no faster than its push does (sfeLimbBent's slope is
// under 1), the two turns together by no more than root 2 of that. A sprig's turn about its stalk: 2 pi its beat, its
// second wave 0.25 of it at 2.3 the beat. The wind's own changes of speed and way, over seconds, are left out.
SFE_LIMB_FN vec3 sfeLimbTurnRates(float give, float hz, float flutter, float flutterHz, float speed, float swing) {
    float lean = kSfeLimbGustRate * (1.0f + 1.6f * swing) + 6.2831853f * (1.0f + 0.6f * 0.83f) * swing * abs(hz);
    return vec3(1.4142136f * abs(give) * speed * speed * lean,
                6.2831853f * (0.75f + 0.25f * 2.3f) * abs(flutter * flutterHz) * speed, 0.0f);
}

// Metres a second a point of a limb goes at the most by the limb's own turns (`rates`, sfeLimbTurnRates) at `share` of
// them (sfeLimbShare): those of its lean by how far it is from the pivot (`fromPivot`, at rest), that about its stalk
// by how far from the stalk (`dir`, unit, pivot to tip).
SFE_LIMB_FN float sfeLimbOwnSpeedMost(vec3 fromPivot, vec3 dir, float share, vec3 rates) {
    vec3 aside = fromPivot - dir * dot(fromPivot, dir);
    return share * (rates.x * sqrt(dot(fromPivot, fromPivot)) + rates.y * sqrt(dot(aside, aside)));
}

// And by the turns of every limb it hangs on, down to the ground, in the model's own metres: sfeLimbTurnRates summed
// over them by the sums the model's loading gives each limb (Limbs::speedSums), each of a holder's numbers times the
// farthest a point of the limb can be from that holder's pivot at its share of the holder's turn: `sumLean` of its lean,
// `sumBeat` of its lean times its beat, `sumFlutter` of its flutter times its flutter's beat; then what all limbs are
// moved by (`lean`, `pace`, `flutter`, `swing`: record 0), the wind's speed over kSfeLimbWindRef (`speed`) and how much
// quicker a copy swings than its model (`quicker`, 1 over its scale). On a birch and a pine, swayed half a minute frame
// by frame, a leaf's fastest is 1.1-1.2 of this and its own together at the middle, a point of the wood's 3.7.
SFE_LIMB_FN float sfeLimbHeldSpeedMost(float sumLean, float sumBeat, float sumFlutter, float lean, float pace, float flutter,
                                       float swing, float speed, float quicker) {
    float press = kSfeLimbGustRate * (1.0f + 1.6f * swing) * sumLean;
    float beat = 6.2831853f * (1.0f + 0.6f * 0.83f) * swing * pace * quicker * sumBeat;
    float sway = 1.4142136f * lean * speed * speed * (press + beat);
    float shiver = 6.2831853f * (0.75f + 0.25f * 2.3f) * flutter * pace * speed * sumFlutter;
    return sway + shiver;
}
#endif
