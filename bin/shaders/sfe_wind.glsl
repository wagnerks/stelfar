#ifndef SFE_WIND_GLSL
#define SFE_WIND_GLSL
// How the wind moves a vertex of whatever sways in it. Include after sfe.glsl, and after sfe_material_table.glsl
// unless SFE_WIND_TREES_ONLY is defined.

// Gusts roll over the land in the direction the wind blows, so a field bows in waves, not all at once. 0.2..1 at
// `root`, a point on the ground; `wind` as below.
float sfeWindGust(vec2 root, vec4 wind) {
    float travel = dot(root, wind.xz);
    return 0.6 + 0.4 * sin(travel * 0.06 - wind.w * 1.1) * sin(travel * 0.021 - wind.w * 0.43 + 1.3);
}

// Each plant a little out of step with its neighbours.
float sfeWindPhase(vec2 root) {
    return float(sfeCellHash(ivec2(floor(root * 4.0))) >> 8u) / 16777216.0 * 6.2831853;
}

// A tree in the wind: a stiff trunk that hardly leans, and boughs that swing, each out of step with the others, the
// further out from the trunk the more. `wind` is the shared block's: xz the unit direction it blows along, y its
// strength (0..1), w seconds. `root` is where the trunk stands. `boughs` 1 for the tree itself, 0 for its impostor: a
// tree far away leans like the one that replaces it up close, too far off for its boughs to be seen to swing.
vec3 sfeWindSwayTree(vec3 worldPos, vec3 root, vec4 wind, float boughs) {
    float strength = wind.y;
    if (strength <= 0.0) {
        return vec3(0.0);
    }
    vec2 along = wind.xz;
    vec2 across = vec2(-along.y, along.x);
    float seconds = wind.w;
    float height = max(worldPos.y - root.y, 0.0);
    float gust = sfeWindGust(root.xz, wind);
    float phase = sfeWindPhase(root.xz);

    // The trunk's bend grows with the square of the height, and past 12 metres, where a tall trunk stiffens, only with it.
    float bend = min(height * height * 0.0012, height * 0.015) * strength;
    vec2 push = along * bend * gust + across * bend * 0.3 * sin(seconds * 0.9 + phase);
    push += along * bend * 0.25 * sin(seconds * 1.7 + phase);
    // A bough swings with the gusts and on its own beat, and bobs as it swings: by how far it reaches out from the trunk,
    // and none low down, where a trunk starts or a log lies.
    vec2 off = worldPos.xz - root.xz;
    float reach = length(off);
    float bough = boughs * reach * 0.08 * strength * smoothstep(0.3, 2.0, reach) * smoothstep(0.5, 2.5, height);
    float beat = phase + dot(off, vec2(0.9, 0.7)) + height * 0.35;
    push += along * bough * (0.5 * gust + 0.5 * sin(seconds * 1.9 + beat)) + across * bough * 0.4 * sin(seconds * 1.3 + beat * 1.3);
    float bob = bough * 0.3 * sin(seconds * 2.3 + beat);
    // The leaves shiver on their own, faster and smaller.
    float leaves = min(height * 0.12, 1.0) * 0.03 * strength;
    vec3 flutter = vec3(sin(seconds * 4.3 + worldPos.x * 0.9 + phase),
                        sin(seconds * 5.1 + worldPos.z * 1.1) * 0.5,
                        cos(seconds * 3.7 + worldPos.y * 0.7 + phase)) * leaves;
    float lift = dot(push, push) / max(2.0 * height, 0.5);
    return vec3(push.x, bob - lift, push.y) + flutter;
}

#ifdef SFE_WIND_LIMBS
// A plant whose limbs its model names (renderModule/Limbs.h): a shader that defines SFE_WIND_LIMBS before this reads
// them, its pipeline binding them at 38 of set 0 and the vertex's colour (Vertex3D::color) at location 8.
#include "sfe_limbs.glsl"

// Every model's limbs back to back, four vec4 each: its pivot and its holder's place here (0 for none); its axis, pivot
// to tip, and its lean at kSfeLimbWindRef; its beat, a sprig's flutter, its phase and its flutter's beat; x the power
// its sag goes as along it (sfeLimbShare), yzw the sums for how fast its holders turn its points (sfeLimbHeldSpeedMost,
// Limbs::speedSums). The first holds
// what they are all moved by (Params group Wind): x their lean, y their pace, z the leaves' flutter, w their swing; then
// the metres a second of a full wind and the pixels of motion left unseen (sfeWindLimbsSpeed).
struct SfeLimb {
    vec4 pivot;
    vec4 axis;
    vec4 beat;
    vec4 shape;
};
layout(SFE_SET(0, 38), std430) readonly buffer SfeLimbs {
    SfeLimb sfeLimbs[];
};

// Whether a vertex hangs on a limb: Limbs::attach puts its limb's place here in its colour's red and 2 in its alpha, out
// of any colour's reach.
bool sfeOnLimb(vec4 colour) {
    return colour.a > 1.5 && colour.r >= 1.0;
}

// `p`, a point of the model (its own axes and metres, at rest), and its normal `n`, as the wind turns them about the
// vertex's limb and then each of its holders down to the ground: a leaf flutters on its own, swings with its twig, the
// twig with its branch and all of it with the trunk. `model` the entity's transform (a copy smaller than the model
// swings as much and faster, by its length), `wind` the shared block's (see below); the gust is the one at its root.
void sfeWindLimbs(inout vec3 p, inout vec3 n, vec4 colour, mat4 model, vec4 wind) {
    SfeLimb numbers = sfeLimbs[0];
    float speed = wind.y * numbers.axis.x / kSfeLimbWindRef;
    vec3 blowing = transpose(mat3(model)) * vec3(wind.x, 0.0, wind.z);
    float scale = length(blowing);
    if (speed <= 0.0 || scale < 1e-6) {
        return;
    }
    vec3 along = blowing / scale;
    vec3 across = normalize(vec3(along.z, 0.0, -along.x) + vec3(1e-6, 0.0, 0.0));
    float gust = sfeWindGust(model[3].xz, wind);
    vec3 rest = p;
    uint at = uint(colour.r + 0.5);
    for (int depth = 0; depth < kSfeLimbDepth && at > 0u && at < uint(sfeLimbs.length()); ++depth) {
        SfeLimb limb = sfeLimbs[at];
        vec3 pivot = limb.pivot.xyz;
        vec3 axis = limb.axis.xyz;
        float reach = max(dot(axis, axis), 1e-8);
        float share = sfeLimbShare(dot(rest - pivot, axis) / reach, limb.shape.x);
        vec3 angles = sfeLimbAngles(limb.axis.w * numbers.pivot.x, limb.beat.x * numbers.pivot.y / scale,
            limb.beat.y * numbers.pivot.z, limb.beat.w * numbers.pivot.y, limb.beat.z, speed, gust, numbers.pivot.w, wind.w,
            limb.shape.x);
        vec3 dir = axis * inversesqrt(reach);
        p = pivot + sfeLimbTurn(p - pivot, dir, along, across, angles, share);
        n = sfeLimbTurn(n, dir, along, across, angles, share);
        at = uint(max(limb.pivot.w, 0.0) + 0.5);
    }
}

// Metres a second the wind moves a vertex on a limb at the most (sfeOnLimb), in the world: `p` the point at rest as
// sfeWindLimbs takes it, `colour` its, the entity's transform `model` and the shared block's `wind`. By its own limb's
// turns at its share of them (sfeLimbOwnSpeedMost) and its holders' by the limb's sums (sfeLimbHeldSpeedMost). Where
// that over the time from the frame before is under the pixels sfeLimbs[0].axis.y (Params Wind/unseen motion), a shader
// may leave the wind out of the vertex's motion and not walk last frame's limbs again.
float sfeWindLimbsSpeed(vec3 p, vec4 colour, mat4 model, vec4 wind) {
    SfeLimb numbers = sfeLimbs[0];
    float scale = length(transpose(mat3(model)) * vec3(wind.x, 0.0, wind.z));
    uint at = uint(colour.r + 0.5);
    if (scale < 1e-6 || at == 0u || at >= uint(sfeLimbs.length())) {
        return 0.0;
    }
    SfeLimb own = sfeLimbs[at];
    float speed = wind.y * numbers.axis.x / kSfeLimbWindRef;
    vec3 fromPivot = p - own.pivot.xyz;
    float reach = max(dot(own.axis.xyz, own.axis.xyz), 1e-8);
    float share = sfeLimbShare(dot(fromPivot, own.axis.xyz) / reach, own.shape.x);
    vec3 rates = sfeLimbTurnRates(own.axis.w * numbers.pivot.x, own.beat.x * numbers.pivot.y / scale, own.beat.y * numbers.pivot.z,
        own.beat.w * numbers.pivot.y, speed, numbers.pivot.w);
    return scale * (sfeLimbOwnSpeedMost(fromPivot, own.axis.xyz * inversesqrt(reach), share, rates)
        + sfeLimbHeldSpeedMost(own.shape.y, own.shape.z, own.shape.w, numbers.pivot.x, numbers.pivot.y, numbers.pivot.z,
            numbers.pivot.w, speed, 1.0 / scale));
}
#endif

#ifndef SFE_WIND_TREES_ONLY
// `root` is where the swaying thing stands (its entity's origin), `material` its entry in the material table.
vec3 sfeWindSway(vec3 worldPos, vec3 root, uint material, vec4 wind) {
    uint mask = uint(sfeMaterials[material].mapMask + 0.5);
    bool tree = (mask & 32u) != 0u;
    bool plant = (mask & 64u) != 0u;
    float strength = wind.y;
    if ((!tree && !plant) || strength <= 0.0) {
        return vec3(0.0);
    }
    if (tree) {
        return sfeWindSwayTree(worldPos, root, wind, 1.0);
    }
    // Grass and bushes lean with the wind from the ground up and spring back quickly.
    vec2 along = wind.xz;
    vec2 across = vec2(-along.y, along.x);
    float seconds = wind.w;
    float height = max(worldPos.y - root.y, 0.0);
    float gust = sfeWindGust(root.xz, wind);
    float phase = sfeWindPhase(root.xz);

    float bend = (height * 0.18 + height * height * 0.08) * strength;
    vec2 push = along * bend * (gust + 0.35 * sin(seconds * 2.6 + phase)) + across * bend * 0.25 * sin(seconds * 3.1 + phase * 1.7);
    float lift = dot(push, push) / max(2.0 * height, 0.1);
    return vec3(push.x, -lift, push.y);
}
#endif

#endif
