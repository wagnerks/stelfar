#ifndef SFE_SPECK_GLSL
#define SFE_SPECK_GLSL
#include "sfe_particle.glsl"
// A speck drawn over the resolved picture after TAA (ParticleSpritePass, particle_sprite.vs, .fs), which would average
// a thing a pixel across that moves every frame away to nothing: a mote, a spark, or one of a field's round the camera
// (sfeUserFieldSpeck, sfe_user_speck.glsl). Every one is laid out, lit and cut alike:
// - laid on a square facing the eye, `size` across, or drawn out along its way (`along` half of it) and `size` across
//   it, turned about its way to the eye (a streak of rain, a spark, a splash's card standing on what it fell on);
// - never under kSfeSpeckPixels across: one thinner is drawn that wide, as much fainter (a gnat, a drop far off), down
//   to `faintest` of it at most;
// - lit by what lights everything over the picture: the key light where its shadows let it, the sky, and the lamps and
//   the directional lights past the key (Render::sceneLights) -- every way as much as `diffuse` says, and forwards, to
//   an eye looking into the light, as much as `scatter` says -- plus its own `glow`;
// - cut to its `outline` (kSfeSpeck*), and faded out where it meets what is behind it, not cut off along it.
// Its light is added to the picture, and `cover` of `amount` of what is behind it taken away.
struct SfeSpeck {
    vec3 at;         // its middle, in the world
    float size;      // metres across (across its way, for one drawn out)
    vec3 along;      // half its length along its way, in the world; nought for one facing the eye
    float amount;    // how much of it there is, 0 none: its light and what it hides alike
    vec3 albedo;     // what it gives back of the light falling on it
    float cover;     // the share of what is behind it it hides, of its amount: 1 a puff of smoke, 0 a glint
    vec3 glow;       // its own light, as much as the key's radiance would be
    float diffuse;   // how much of the light falling on it it sends every way: a puff, a wing, a drop
    float scatter;   // how much of it it throws forwards, towards an eye looking into the light: dust in a sunbeam
    float faintest;  // the least share of its amount one under kSfeSpeckPixels across is thinned to
    uint outline;    // kSfeSpeck* (sfe_particle.glsl)
    vec4 shape;      // what its outline takes: x how far through its life (0 to 1), y a random number of its own, zw the
                     // outline's own (a streak's: z how far along it its ends begin to fade, 1 not at all; w how far
                     // across it its sides do)
};

// The fewest pixels across a speck is drawn.
const float kSfeSpeckPixels = 1.5;

// A speck that is not drawn.
SfeSpeck sfeSpeckNone() {
    SfeSpeck s;
    s.at = vec3(0.0);
    s.size = 0.0;
    s.along = vec3(0.0);
    s.amount = 0.0;
    s.albedo = vec3(0.0);
    s.cover = 0.0;
    s.glow = vec3(0.0);
    s.diffuse = 0.0;
    s.scatter = 0.0;
    s.faintest = 0.0;
    s.outline = kSfeSpeckRound;
    s.shape = vec4(0.0);
    return s;
}

// How much of a light coming along `toLight` a speck that scatters forwards throws to an eye looking along `fromEye`:
// strongly forwards (Henyey-Greenstein, g 0.65), so specks glow looking into the sun.
float sfeSpeckForward(vec3 fromEye, vec3 toLight) {
    const float g = 0.65;
    float cosTheta = dot(fromEye, toLight);
    return (1.0 - g * g) / pow(1.0 + g * g - 2.0 * g * cosTheta, 1.5) * 0.08;
}
#endif
