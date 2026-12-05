#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_clouds.glsl"
#include "sfe_water.glsl"
// A lake surface. Under it: the lit image, bent by the waves and dimmed by the water the light crosses on its way
// up from the bottom. On it: what the reflected rays run into on screen, or the sky, by Fresnel; the sun's glitter;
// and foam where it is shallow enough to touch the shore.
layout(location = 0) in vec3 vWorld;
layout(location = 1) in vec2 vFlow; // where the surface runs (WaterSurface), metres a second
layout(location = 2) in float vFetch; // metres of open water the wind runs over to here (WaterSurface::Vertex)
layout(location = 0) out vec4 FragColor;

layout(SFE_SET(0, 15), std140) uniform WaterBlock {
    SFE_WATER_PARAMS
} water;
#include "sfe_waves.glsl"

layout(SFE_SET(0, 6)) uniform sampler2D sceneColor;
layout(SFE_SET(0, 7)) uniform sampler2D sceneDepth;
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;
layout(SFE_SET(0, 20)) uniform sampler2D skyLut;
layout(SFE_SET(0, 21)) uniform sampler2D cloudLayer;
// The clouds' shapes and where they are (sfe_clouds.glsl), for what of them the water shows (sfeCloudsSeen).
layout(SFE_SET(0, 23)) uniform sampler3D cloudShape;
layout(SFE_SET(0, 24)) uniform sampler2D cloudWeather;
// The fine ripple (scripts/water_ripple_texture.py): rg the slope, over a tile this many metres across.
layout(SFE_SET(0, 22)) uniform sampler2D rippleMap;
const float kRippleTile = 4.0;
// The sun's shadow on the water (sfe_sun_shadow.glsl), on these bindings (WaterPass).
#define SFE_SUN_SHADOW_DEPTH SFE_SET(0, 8)
#define SFE_SUN_SHADOW_BLOCK SFE_SET(0, 9)
#define SFE_SUN_SHADOW_MATRICES SFE_SET(0, 10)
#include "sfe_sun_shadow.glsl"

const float PI = 3.14159265;
// How steeply a hump of the drawn swell must face towards or away from the light to take a band's shape.
const float kBandCut = 0.7;
// How far either side of that cut a band's edge is soft.
const float kBandSoft = 0.18;
// How much brighter the surf's band and its white rim are than a ground of their colour in the same light.
const float kFoamLift = 1.5;

// The slope of the surface, in world x/z: a sum of wind waves from about 4 m long down to capillary ripples of a few
// centimetres, each running at the speed deep water gives its length, spread in direction around the wind and
// strongest where a gust roughens the water. Waves shorter than the pixel footprint are left out rather than aliased;
// `variance` gathers the slope they would have had: far off they are too small to draw, but the water they roughen is
// no mirror, and the glitter and reflections spread by it.
vec2 waveSlope(vec2 p, float seconds, float footprint, vec2 stepX, vec2 stepY, vec4 wind, float depth, vec2 toShore, out float variance) {
    vec2 along = wind.xz;
    // Coming into the shallows a wave slows where it is shallowest and swings round until it runs straight at the
    // shore, whatever way the wind blows; it shortens and steepens as it goes. Deeper than a few metres it does not
    // feel the bottom at all.
    float shoaling = dot(toShore, toShore) > 0.5 ? smoothstep(5.0, 0.5, depth) : 0.0;
    float strength = wind.y;
    vec2 slope = vec2(0.0);
    variance = 0.0;

    const int kWaves = 16;
    const float g = 9.81;
    // Wind waves on a lake a few hundred metres across hardly grow past a couple of metres.
    const float kSharpness = 1.05;
    const float kFirstWavelength = 2.2;
    // Gusts darken the water in patches that sweep across it with the wind; between them it lies nearly still.
    float gust = smoothstep(0.25, 0.8, sfeFbm((p - along * seconds * (1.5 + 4.0 * strength)) * 0.05, 3));
    float rough = mix(0.15, 1.0, strength) * mix(0.62, 1.0, gust);
    // Breaks up the regularity of the sines: every wave swells and fades over a few metres, and its crests bend
    // instead of running as straight lines.
    // Both on the scale of the ripples themselves: a slow warp metres wide swirls the whole pattern like something
    // thick being stirred.
    // Waves only shorten along the list, so once one has faded out every later one has too, and all they add is their
    // variance: the breakup, the bend and the sines are only worked out for the waves still drawn.
    // Everything shorter than this is the ripple map's: summing it here only aliases, and the map has mips to
    // average it with.
    const float kFinest = 0.45;
    float wavelength = kFirstWavelength;
    int drawn = 0;
    while (drawn < kWaves && kFirstWavelength * pow(0.72, float(drawn)) > kFinest
        && footprint / (kFirstWavelength * pow(0.72, float(drawn))) < 0.2) {
        ++drawn;
    }
    float breakup = 0.0;
    float wander = 0.0;
    vec2 bent = p;
    if (drawn > 0) {
        // Which way the chop runs here: worked out once for the whole set, not once a wave.
        wander = sfeFbm(p * 0.035, 2) - 0.5;
        breakup = sfeFbm(p * 0.9 + along * seconds * 0.6, 2);
        // Two scales of stirring: a wide slow one that swings whole stretches of the pattern about, and a close one
        // that bends the crests themselves. Without the wide one the same ripple repeats across the water.
        bent = p + (vec2(sfeFbm(p * 0.45, 2), sfeFbm(p * 0.45 + 17.3, 2)) - 0.5) * 1.6
                 + (vec2(sfeFbm(p * 0.07, 2), sfeFbm(p * 0.07 + 5.1, 2)) - 0.5) * 7.0;
    }
    for (int i = 0; i < kWaves; ++i) {
        if (i >= drawn) {
            float steepness = 0.09 * rough * mix(0.45, 1.15, float(i) / float(kWaves)) * mix(0.5, 1.0, strength);
            variance += 0.5 * steepness * steepness;
            continue;
        }
        // Shortened where it feels the bottom.
        float k = 6.2831853 / (shoaling > 0.002 ? wavelength * mix(1.0, 0.7, shoaling) : wavelength);
        // Scattered around the wind, the short ones furthest from it.
        // Wind chop is not one train of waves: they run at every angle to the wind, the short ones most of all.
        float spread = (fract(sin(float(i) * 12.9898 + 4.1) * 43758.5453) * 2.0 - 1.0) * (0.9 + 0.8 * float(i) / float(kWaves));
        // Wandering by where on the water this is, so the crests are not the same straight lines everywhere; each
        // wave takes the turn differently.
        spread += wander * (1.4 + 1.1 * fract(float(i) * 0.618));
        float c = cos(spread);
        float s = sin(spread);
        vec2 dir = vec2(along.x * c - along.y * s, along.x * s + along.y * c);
        if (shoaling > 0.002) {
            dir = normalize(mix(dir, toShore, shoaling));
        }
        // Steepness falls off gently towards the ripples; the longest waves only come up with the wind.
        float steepness = 0.09 * rough * mix(0.45, 1.15, float(i) / float(kWaves)) * mix(0.5, 1.0, strength) * mix(1.0, 1.7, shoaling);
        float amplitude = steepness / k;
        // Its own place in the cycle, from its number rather than a step of it: with even steps the whole set lines
        // up every so many metres and the water reads as a tiled pattern.
        float phase = k * dot(dir, bent) - sqrt(g * k) * seconds + fract(sin(float(i) * 78.233 + 1.7) * 43758.5453) * 6.2831853;
        // Peaked crests over wide flat troughs, as wind ripples are, instead of a sine's rounded swell: the height
        // exp(sharpness * (sin - 1)), its slope scaled back so the mean stays that of the sine.
        float peak = exp(kSharpness * (sin(phase) - 1.0)) * kSharpness;
        // Broken along its own crest: a wind ripple runs a few metres and dies, and the next one starts somewhere
        // else. Without this every crest is a line across the whole lake and the water reads as corrugated.
        vec2 crest = vec2(-dir.y, dir.x);
        float swell = 0.5 + 0.5 * sin(dot(crest, p) * 0.85 + float(i) * 2.3 + breakup * 6.2831853);
        float modulation = mix(0.15, 1.75, swell) * mix(0.6, 1.3, 0.5 + 0.5 * sin(breakup * 6.2831853 * (1.0 + float(i) * 0.37) + float(i)));
        // How far a pixel reaches across this wave, not across the water: seen at a grazing angle a pixel is long
        // one way and short the other, and a wave running along the long way is the one that aliases into streaks.
        float across = abs(dot(dir, stepX)) + abs(dot(dir, stepY));
        // Gone before a wave is two pixels long: nearer the limit its crests alias into lines.
        float fade = 1.0 - smoothstep(0.06, 0.2, across / wavelength);
        slope += dir * (amplitude * k * cos(phase) * peak * modulation * fade);
        variance += 0.5 * steepness * steepness * (1.0 - fade);
        // Not a clean ratio, and not the same one twice: harmonics of one length are what a pattern repeats on.
        wavelength *= 0.72 + (fract(sin(float(i) * 45.164 + 9.7) * 43758.5453) - 0.5) * 0.12;
    }
    return slope;
}

// The fine ripple map at `at` in two layers of different sizes, sliding over each other by `drift`.
vec2 rippleAt(vec2 at, vec2 drift) {
    return (texture(rippleMap, (at + drift) / kRippleTile).xy - 0.5) * 2.0
         + (texture(rippleMap, (at * 0.63 - drift * 0.8 + 13.7) / kRippleTile).xy - 0.5) * 1.4;
}

#include "sfe_reflection.glsl"

// Metres of water at `uv` over what is drawn there, under a surface at `level`; deep where nothing is.
float depthAt(vec2 uv, float level) {
    vec3 at = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    return dot(at, at) < 1e-6 ? 50.0 : max(level - at.y, 0.0);
}

// What an application makes of its water (sfe_user_water.glsl; the engine's defaults leave it as it is).
#include "sfe_user_water.glsl"

void main() {
    // No discard: the quad is the water square exactly, and without one the depth test rejects what stands in front of
    // the water before this runs.
    float level = vWorld.y;
    float seconds = water.sunColor.w;
    vec3 toSun = water.toSun.xyz;
    vec3 sun = water.sunColor.rgb;
    float brightness = water.cameraPos.w;

    vec3 toEye = water.cameraPos.xyz - vWorld;
    float eyeDistance = length(toEye);
    vec3 V = toEye / eyeDistance;
    vec2 uv = gl_FragCoord.xy * water.look.yz;
    float footprint = length(fwidth(vWorld.xz));

    // What lies under this pixel, straight down the view ray.
    vec3 bottom = sfeScenePosition(sceneDepth, uv, matrices.invProjection, matrices.invView);
    // Nothing drawn under the water here (the far side of the square): take it as deep.
    float depthBelow = dot(bottom, bottom) < 1e-6 ? 50.0 : max(level - bottom.y, 0.0);

    // Which way the shore lies and how steeply the bottom rises to it: from the depth a couple of pixels to either side of
    // this one, wider than the 2x2 block derivatives see, so the surf's lines laid by it run smooth. Only where the screen
    // still tells the world apart: at a grazing angle a pixel covers metres of water and the slope it reads is noise.
    vec2 toShore = vec2(0.0);
    float bottomSlope = 0.0;
    {
        vec2 alongX = dFdx(vWorld.xz) * 2.0;
        vec2 alongY = dFdy(vWorld.xz) * 2.0;
        float det = alongX.x * alongY.y - alongX.y * alongY.x;
        if (abs(det) > 1e-5 && footprint < 1.5 && depthBelow < 12.0) {
            vec2 px = water.look.yz * 2.0;
            float dx = (depthAt(uv + vec2(px.x, 0.0), level) - depthAt(uv - vec2(px.x, 0.0), level)) * 0.5;
            float dy = (depthAt(uv + vec2(0.0, px.y), level) - depthAt(uv - vec2(0.0, px.y), level)) * 0.5;
            vec2 gradient = vec2(alongY.y * dx - alongX.y * dy, alongX.x * dy - alongY.x * dx) / det;
            bottomSlope = length(gradient);
            if (bottomSlope > 1e-4) {
                toShore = -gradient / bottomSlope;
            }
        }
    }
    // How far out from the water's edge this is, as on a shore rising one in kShoreRise: the depth, which runs on smoothly
    // where the slope of the bottom jumps from one of the ground's triangles to the next. The surf's lines are laid out
    // by it: wider where a shelf runs out flat, as waves break further out there, narrower against a steep bank.
    const float kShoreRise = 12.0;
    float shoreDistance = depthBelow * kShoreRise;
    // Not as straight as the ground's contours run: wandering a little either way.
    shoreDistance += (sfeFbm(vWorld.xz * 0.45, 2) - 0.5) * 0.7;

    float variance;
    vec2 slope = waveSlope(vWorld.xz, seconds, footprint, dFdx(vWorld.xz), dFdy(vWorld.xz), water.wind, depthBelow, toShore, variance);
    // The wind's waves, the ones the surface rises and falls by near the eye and what floats rides (sfe_waves.glsl),
    // under the chop above.
    slope += sfeWaveSlope(vWorld.xz, vFetch, seconds, dFdx(vWorld.xz), dFdy(vWorld.xz), variance);
    // And the wakes of what goes through it (a boat's), as what floats rides them too.
    vec4 wake = sfeWakes(vWorld.xz, seconds, 0.0, dFdx(vWorld.xz), dFdy(vWorld.xz), variance);
    slope += wake.yz;
    float spread = sqrt(variance);
    {
        // The ripples the sum left out because they are smaller than a pixel: taken from the baked map instead, where
        // the mip chain averages them into a sheen rather than aliasing them into streaks. Two layers of it at
        // different sizes, sliding over each other with the wind, so the tile does not read as a pattern.
        vec2 drift = water.wind.xz * (0.4 + 0.9 * water.wind.y) * seconds;
        // Where the water runs its ripples go with it: two copies each carried along for a few seconds and brought back
        // while the other shows, so the map is not drawn out without end where the flow differs from place to place.
        const float kFlowCycle = 3.0;
        float phaseA = fract(seconds / kFlowCycle);
        float phaseB = fract(seconds / kFlowCycle + 0.5);
        vec2 fine = mix(rippleAt(vWorld.xz - vFlow * phaseA * kFlowCycle, drift),
                        rippleAt(vWorld.xz - vFlow * phaseB * kFlowCycle + vec2(5.3, 2.9), drift), abs(2.0 * phaseA - 1.0));
        slope += fine * spread * 0.8;
        // Water running fast over a shallow bed (a river's riffle) breaks over what lies under it into a jumble of small
        // steep waves, whatever the wind: ripples of its own, smaller than the wind's, the stronger the faster it runs and
        // the shallower it is, carried along it as the rest.
        float broken = smoothstep(0.45, 1.1, length(vFlow)) * (1.0 - smoothstep(0.4, 1.4, depthBelow));
        if (broken > 0.0) {
            vec2 chop = mix(rippleAt(vWorld.xz * 2.3 - vFlow * phaseA * kFlowCycle * 2.3, vec2(0.0)),
                            rippleAt(vWorld.xz * 2.3 - vFlow * phaseB * kFlowCycle * 2.3 + vec2(3.1, 7.7), vec2(0.0)), abs(2.0 * phaseA - 1.0));
            slope += chop * 0.3 * broken;
        }
        slope += sfeUserWaterSlope(vWorld.xz, seconds);
        // What is drawn is no longer only guessed at: the rest still spreads the glitter and the reflections.
        spread *= 0.55;
    }
    // Where something raises ripples: the wind, in the patches its gusts roughen (none in still air, all over in a
    // breeze), and a wake behind what goes through.
    float windGust = smoothstep(0.25, 0.8, sfeFbm((vWorld.xz - water.wind.xz * seconds * (1.5 + 4.0 * water.wind.y)) * 0.05, 3));
    float ripples = max(smoothstep(0.1, 0.55, water.wind.y) * mix(0.35, 1.0, windGust), wake.w);

    // The drawn swell (the look's bands): soft humps laid over the water in place of the fine ripples, as much as the look
    // asks and as the water is raised (none on still water), gone where a pixel grows too coarse for its shapes. It bends
    // what is seen through the water and what it mirrors as the ripples did.
    float bandSize = max(water.styleLook.z, 0.05);
    float bands = water.styleLook.y * ripples * (1.0 - smoothstep(0.08, 0.3, footprint / bandSize));
    vec2 along = dot(water.wind.xz, water.wind.xz) > 1e-6 ? normalize(water.wind.xz) : vec2(1.0, 0.0);
    vec3 drawn = bands > 0.0 ? sfeDrawnSwell(vWorld.xz, seconds, bandSize, along) : vec3(0.5, 0.0, 0.0);
    slope = slope * mix(1.0, 0.3, bands) + drawn.yz * bandSize * 0.12 * bands;
    vec3 N = normalize(vec3(-slope.x, 1.0, -slope.y));
    vec3 skyLight = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0)) * brightness * PI;
    // The sun where nothing stands between it and the water, as on the ground: the water a flat plane, its steps across
    // it known exactly. What the sun lights on it -- the water's own colour, the glitter, the foam and what lies on
    // the water -- by that.
    float sunLit = 1.0 - cascadedShadow.direction_intensity.w
        * ShadowCascadedCalculation(vWorld, vec3(0.0, 1.0, 0.0), false, 0.0);
    vec3 sunHere = sun * sunLit;
    // The water here as an application leaves it (sfe_user_water.glsl): its albedo, clarity, mirror and surf colour,
    // and a value of its own for what it lays on the surface further down.
    SfeWaterPlace place = sfeWaterPlace(water.shallow, water.deep, water.foamLook, water.look.x);
    float user = sfeUserWater(vWorld.xz, place);
    // In the shade the sky is dimmed as well, as on the ground (shadowAmbient).
    vec3 skyHere = skyLight * mix(water.current.z, 1.0, sunLit);

    // Seen from under the water: out through the surface only inside the circle overhead the light bends into (about
    // 49 degrees from straight up), and past it the surface is a mirror of the dim water below. The water between the
    // eye and here is the underwater pass's. Seen so only where the eye is under the water, as that pass takes it: under
    // the surface over the eye itself (`surface.y`, with the waves there) and inside the water's square. Not by this
    // point's own level: a stream runs downhill, and up the slope ahead of an eye on its bank its surface lies higher
    // than the eye and is still seen from above (drawn from below there, it came out as a black sheet).
    bool eyeUnder = water.cameraPos.y < water.surface.y
        && all(lessThan(abs(water.cameraPos.xz - water.surface.xz), vec2(water.surface.w)));
    if (eyeUnder) {
        vec3 T = refract(-V, -N, 1.33);
        vec3 through = textureLod(sceneDepth, uv, 0.0).r >= 1.0
            ? sfeSky(skyLut, cloudLayer, sfeCloudsSeen(cloudShape, cloudWeather, skyLut, water.cameraPos.xyz, T, toSun, sun, brightness, water.toSun.w, water.paint[12].w, sfeCloudDrift(water.wind, seconds), water.paint, water.clouds), T, toSun, sun, brightness, water.toSun.w, sfeCloudDrift(water.wind, seconds), seconds, true, water.wind.w, water.paint)
            : texture(sceneColor, uv + T.xz * 0.02).rgb;
        float mirror = dot(T, T) < 1e-6 ? 1.0 : 0.02 + 0.98 * pow(1.0 - max(T.y, 0.0), 5.0);
        // Past the window the surface mirrors the water under it: as the eye under the water sees it a little way off
        // (water_under.fs), halfway to the deep colour.
        vec3 mirrored = mix(sfeWaterColour(place, level - water.cameraPos.y), place.deep, 0.4);
        vec3 body = sfeWaterLit(mirrored, sunHere, toSun, skyHere) * 1.1;
        // As dark as the deep it mirrors, as far as the look's under dark asks (water_under.fs).
        body = mix(body, sfeWaterLit(place.deep, sunHere, toSun, skyHere) * 0.5, water.underTone.z * 0.7);
        FragColor = vec4(mix(through, body, mirror), 1.0);
        return;
    }


    // Refraction: the image under the surface displaced by the waves, less where it is shallow, and not onto
    // something that stands above the water.
    vec2 bend = N.xz * 0.05 * clamp(depthBelow, 0.0, 1.0) / max(1.0, eyeDistance * 0.08);
    vec2 refractUv = uv + bend;
    vec3 refractBottom = sfeScenePosition(sceneDepth, refractUv, matrices.invProjection, matrices.invView);
    if (refractBottom.y > level) {
        refractUv = uv;
        refractBottom = bottom;
    }
    vec3 under = texture(sceneColor, refractUv).rgb;
    bool bottomSeen = dot(refractBottom, refractBottom) > 1e-6;
    float depthHere = bottomSeen ? max(level - refractBottom.y, 0.0) : 50.0;
    // Caustics: the waves focus sunlight into a drifting net of bright lines on the bottom, as far down as the water
    // still lets the sun through.
    if (bottomSeen) {
        under *= sfeCausticLight(refractBottom, level, toSun, seconds, 1.0 + 2.0 * place.depth, water.lightLook.x,
            water.lightLook.y, length(fwidth(refractBottom.xz)), water.shoreLook.x);
    }
    float path = bottomSeen ? distance(refractBottom, vWorld) : 50.0;

    // The water's colour by its depth, from the shallow one to the deep one; what lies under it shows through it as far
    // as it is clear, taking on the shallow colour the deeper it lies.
    vec3 body = sfeWaterLit(sfeWaterColour(place, depthHere), sunHere, toSun, skyHere);
    vec3 shallowTint = place.shallow / max(max(place.shallow.r, place.shallow.g), max(place.shallow.b, 1e-3));
    under *= mix(vec3(1.0), shallowTint, 1.0 - exp(-depthHere * 3.0));
    // What lies under it is seen by the light that went down to it and came back up to the eye, through the water both
    // ways: the deeper and the further off, the darker and the more of the water's own colour.
    vec3 through = sfeWaterThrough(place, depthHere + path) * exp(-path / max(place.clarity, 0.05));
    vec3 refracted = under * through + body * (1.0 - through);

    // Reflection: whatever on screen the reflected ray runs into, faded out towards the screen's edge, and the sky
    // where it finds nothing. What is off screen is not reflected: a mirrored camera drawing the scene a second time
    // cost more than all the rest of the water, for the tree tops above the top of the frame.
    vec3 R = reflect(-V, N);
    R.y = abs(R.y);
    // The sky only where the reflection lets some of it through.
    vec3 reflected;
    vec2 hitUv;
    // A ray that leaves the water steeply has nothing to meet but sky: what stands on the shore is low and far, and
    // marching for it only to miss is most of the pass. Near the shore, where reeds and branches lean over the water,
    // it is still worth looking.
    bool worthMarching = water.look.w > 0.5 && (R.y < 0.4 || depthBelow < 1.5);
    if (worthMarching && sfeMarchReflection(vWorld + vec3(0.0, 0.02, 0.0), normalize(R), level, eyeDistance, water.look.yz, hitUv)) {
        float onScreen = sfeReflectionOnScreen(hitUv);
        vec3 hitColor = texture(sceneColor, hitUv).rgb;
        reflected = onScreen >= 1.0 ? hitColor
            : mix(sfeSky(skyLut, cloudLayer, sfeCloudsSeen(cloudShape, cloudWeather, skyLut, water.cameraPos.xyz, R, toSun, sun, brightness, water.toSun.w, water.paint[12].w, sfeCloudDrift(water.wind, seconds), water.paint, water.clouds), R, toSun, sun, brightness, water.toSun.w, sfeCloudDrift(water.wind, seconds), seconds, false, water.wind.w, water.paint), hitColor, onScreen);
    }
    else {
        reflected = sfeSky(skyLut, cloudLayer, sfeCloudsSeen(cloudShape, cloudWeather, skyLut, water.cameraPos.xyz, R, toSun, sun, brightness, water.toSun.w, water.paint[12].w, sfeCloudDrift(water.wind, seconds), water.paint, water.clouds), R, toSun, sun, brightness, water.toSun.w, sfeCloudDrift(water.wind, seconds), seconds, false, water.wind.w, water.paint);
    }
    // What it mirrors in the water's own hue, as much as the look asks: its brightness kept, the colour the water's.
    if (water.styleLook.x > 0.0) {
        vec3 hue = sfeWaterColour(place, max(depthHere, place.depth));
        hue /= max(max(hue.r, hue.g), max(hue.b, 1e-3));
        reflected = mix(reflected, dot(reflected, vec3(0.2126, 0.7152, 0.0722)) * hue * 1.3, water.styleLook.x);
    }

    float cosTheta = max(dot(N, V), 0.0);
    float fresnel = 0.02 + 0.98 * pow(1.0 - cosTheta, 5.0);
    // As much of the mirror as the place keeps.
    fresnel *= place.mirror;
    vec3 color = mix(refracted, reflected, fresnel);

    // The drawn swell's shapes: where a hump turns from the light, a darker one in the deep colour, where it turns to it,
    // a paler one; soft edged, as patches of colour laid on wet.
    if (bands > 0.0) {
        vec2 towardsLight = dot(toSun.xz, toSun.xz) > 1e-4 ? normalize(toSun.xz) : along;
        float facing = dot(drawn.yz, towardsLight) * bandSize;
        float px = max(fwidth(facing), kBandSoft);
        // None of the dark ones over the last few centimetres of water: there the light ones alone, as over sand.
        float darker = smoothstep(kBandCut - px, kBandCut + px, -facing) * smoothstep(0.1, 0.6, depthBelow);
        float lighter = smoothstep(kBandCut - px, kBandCut + px, facing);
        vec3 deepLit = sfeWaterLit(place.deep, sunHere, toSun, skyHere);
        vec3 paleLit = sfeWaterLit(mix(place.shallow, vec3(1.0), 0.5), sunHere, toSun, skyHere);
        color = mix(color, mix(color, deepLit, 0.55), darker * bands);
        color = mix(color, mix(color, paleLit, 0.45), lighter * bands);
    }
    // This point in a frame the surface current carries along: what is laid out by it drifts with the water, as what
    // floats on it does.
    vec2 drifted = vWorld.xz - (water.current.xy + vFlow) * seconds;
    // What an application lays on the surface (sfe_user_water.glsl), drawn over the water's colour; `film` is how much
    // of the sun's glitter it hides.
    float film = sfeUserWaterFilm(user, drifted, depthBelow, toSun, sunHere, skyLight, seconds, color);

    // The sun's glitter: a sharp lobe on the waves, softened in the distance where many facets share a pixel.
    vec3 H = normalize(V + toSun);
    // As rough as the detail left out makes it: far off a wide, soft path of light instead of a hard mirror streak.
    float roughness = clamp(sqrt(sqrt(0.0016 + 2.0 * variance + footprint * footprint * 0.0004)), 0.1, 0.6);
    float a2 = roughness * roughness * roughness * roughness;
    float nh = max(dot(N, H), 0.0);
    float d = nh * nh * (a2 - 1.0) + 1.0;
    float ggx = a2 / (PI * d * d);
    float sunFresnel = 0.02 + 0.98 * pow(1.0 - max(dot(H, V), 0.0), 5.0);
    color += sunHere * ggx * sunFresnel * max(dot(N, toSun), 0.0) * 0.07 / max(cosTheta, 0.1) * (1.0 - film);

    // Glints: here and there a facet of a wave turns the sun straight into the eye and flashes as a small round dot. One
    // in each cell a few centimetres across at most (never closer than 16 pixels), each flashing on a beat of its own,
    // along the path of light the sun lays on the water and, as far as the look spreads them, over all of it in the sun.
    if (water.lightLook.z > 0.0 && toSun.y > 0.0) {
        float cellSize = max(water.lightLook.w, footprint * 16.0);
        vec2 g = vWorld.xz / cellSize;
        ivec2 cell = ivec2(floor(g));
        uint h = sfeCellHash(cell + ivec2(31, 17));
        vec2 r = vec2(float(h & 0xffffu), float(h >> 16u)) / 65535.0;
        // The way from its centre to here on the screen, in pixels (through the metres a pixel steps across the water each
        // way): a dot round on the screen however flat the water is seen.
        vec2 metres = (g - vec2(cell) - 0.25 - 0.5 * r) * cellSize;
        mat2 perPixel = mat2(dFdx(vWorld.xz), dFdy(vWorld.xz));
        vec2 p = abs(determinant(perPixel)) > 1e-12 ? inverse(perPixel) * metres : vec2(1e3);
        float radius = 0.5 * water.underTone.y * (0.6 + 0.8 * r.x);
        float spot = 1.0 - smoothstep(radius - 0.75, radius + 0.75, length(p));
        float beat = smoothstep(0.55, 1.0, 0.5 + 0.5 * sin(seconds * (2.0 + 4.0 * r.x) + r.y * 40.0));
        // The path of light: a wide lobe round the sun's reflection, wider the rougher the water; off it, as many as the
        // look spreads, where ripples tilt facets far enough to throw the sun off its path.
        float lobe = pow(max(dot(N, H), 0.0), mix(120.0, 25.0, clamp(spread * 6.0, 0.0, 1.0)));
        float shown = max(lobe, water.underTone.x * 0.4 * ripples * smoothstep(0.0, 0.3, toSun.y));
        color += sunHere * spot * beat * shown * water.lightLook.z * (1.0 - film);
    }

    // The water line itself: fade into the wet ground over the last few centimetres instead of a hard edge.
    float waterLine = smoothstep(0.0, 0.04, depthBelow);
    if (waterLine < 1.0) {
        color = mix(texture(sceneColor, uv).rgb, color, waterLine);
    }
    // Surf along the shore, as lines laid by the distance to the water's edge: a band hugging the edge, its outer side
    // wandering softly, a white rim inside it where the water touches, and lines further out rolling in onto it every
    // couple of seconds, broken into lengths, thinning out as they come. Round whatever stands in the water too, where the
    // depth falls off sharply against it. Cut hard, as a painter outlines a shore; the lines reach further out the harder
    // the wind blows, and on a water too narrow for the wind to raise breaking waves (`surf` of its fetch) only the edge
    // is left.
    float surf = smoothstep(water.surf.x, water.surf.y, vFetch);
    float reach = water.foamLines.x * mix(0.6, 1.3, water.wind.y);
    if (water.foamLook.w > 0.0 && shoreDistance < reach + water.foamLines.w * 2.0 && footprint < 2.0) {
        float pixel = max(fwidth(shoreDistance), 1e-4);
        float rag = sfeFbm(drifted * 0.8, 2) - 0.5;
        float edgeWidth = water.foamLines.w * (1.0 + 0.7 * rag);
        // The band and its rim by the depth alone: the lines' wander would smear a narrow band over a wide strip.
        float fromEdge = depthBelow * kShoreRise;
        float edge = 1.0 - smoothstep(edgeWidth - pixel, edgeWidth + pixel, fromEdge);
        float rimWidth = water.shoreLook.y * (1.0 + 0.6 * rag);
        float rim = 1.0 - smoothstep(rimWidth - pixel, rimWidth + pixel, fromEdge);
        float spacing = max(water.foamLines.y, 0.05);
        float rolled = shoreDistance / spacing + seconds * (0.22 + 0.2 * water.wind.y);
        float line = abs(fract(rolled) - 0.5) * spacing;
        float halfWidth = water.foamLines.z * 0.5 * (0.6 + 0.8 * sfeFbm(drifted * 0.8 + 3.3, 2));
        float lines = 1.0 - smoothstep(halfWidth - pixel, halfWidth + pixel, line);
        // Broken into lengths, each line differently as it comes in.
        lines *= smoothstep(0.4, 0.46, sfeFbm(drifted * 0.7 + floor(rolled) * 7.13, 2));
        lines *= (1.0 - smoothstep(0.55 * reach, reach, shoreDistance)) * smoothstep(edgeWidth, edgeWidth + spacing * 0.3, shoreDistance);
        // Only over a bottom rising gently: against what stands in the water (a stone, a leg) only the edge's band is
        // left, the lines would draw its outline.
        lines *= 1.0 - smoothstep(0.5, 1.0, bottomSlope);
        float foam = max(edge, lines * mix(0.35, 1.0, surf)) * water.foamLook.w;
        // A heap of bubbles takes the light in from any side, so a low sun lights it more than a flat film.
        vec3 foamLight = (sunHere * (0.5 + 0.5 * max(toSun.y, 0.0)) + skyLight) / PI;
        // Lit brighter than a white ground in the same light, so it reads as light on the water, not a grey sheet; the rim
        // white.
        color = mix(color, place.foamColour * foamLight * kFoamLift, clamp(foam, 0.0, 1.0));
        float white = max(max(place.foamColour.r, place.foamColour.g), place.foamColour.b);
        color = mix(color, vec3(white) * foamLight * kFoamLift, clamp(rim * water.foamLook.w, 0.0, 1.0));
    }
    // Where it breaks over a riffle, flecks of foam on it carried off down it: two copies each carried along for a few
    // seconds and brought back while the other shows, as the ripples are (carried for good, `drifted`, the foam was torn
    // into streaks wherever the flow differs from place to place).
    {
        float broken = smoothstep(0.45, 1.1, length(vFlow)) * (1.0 - smoothstep(0.4, 1.4, depthBelow));
        if (broken > 0.0) {
            const float kFoamCycle = 4.0;
            float phaseA = fract(seconds / kFoamCycle);
            float phaseB = fract(seconds / kFoamCycle + 0.5);
            // Thin threads of it (where a noise crosses its middle) and small flecks, in patches.
            vec2 atA = vWorld.xz - vFlow * phaseA * kFoamCycle;
            vec2 atB = vWorld.xz - vFlow * phaseB * kFoamCycle + vec2(7.3, 2.1);
            float threadA = 1.0 - smoothstep(0.012, 0.04, abs(sfeFbm(atA * 2.2, 3) - 0.5));
            float threadB = 1.0 - smoothstep(0.012, 0.04, abs(sfeFbm(atB * 2.2, 3) - 0.5));
            float fleckA = smoothstep(0.74, 0.78, sfeFbm(atA * 6.0, 2));
            float fleckB = smoothstep(0.74, 0.78, sfeFbm(atB * 6.0, 2));
            float shown = abs(2.0 * phaseA - 1.0);
            float foam = mix(max(threadA * 0.8, fleckA), max(threadB * 0.8, fleckB), shown);
            foam *= smoothstep(0.35, 0.6, sfeFbm(vWorld.xz * 0.35 + 11.0, 2)) * broken;
            vec3 foamLight = (sunHere * (0.5 + 0.5 * max(toSun.y, 0.0)) + skyLight) / PI;
            color = mix(color, place.foamColour * foamLight, foam * 0.65);
        }
    }

    // Behind a boat going fast the water its stern and propeller churned: foam in thin threads and flecks as it lies on
    // water, as the riffles' is, in patches, the flecks thicker where it is fresh, thinning out as it is left.
    if (wake.w > 0.01) {
        float thread = 1.0 - smoothstep(0.006, 0.02, abs(sfeFbm(vWorld.xz * 1.7 + vec2(3.1, 0.7), 3) - 0.5));
        float fleck = smoothstep(0.76 - 0.08 * wake.w, 0.79 - 0.08 * wake.w, sfeFbm(vWorld.xz * 8.0, 2));
        float patches = smoothstep(0.3, 0.6, sfeFbm(vWorld.xz * 0.6 + vec2(7.0, 2.0), 2));
        float foam = max(thread * 0.8, fleck) * mix(0.4, 1.0, patches) * wake.w;
        vec3 foamLight = (sunHere * (0.5 + 0.5 * max(toSun.y, 0.0)) + skyLight) / PI;
        color = mix(color, place.foamColour * foamLight, clamp(0.6 * foam, 0.0, 0.6));
    }

    FragColor = vec4(color, 1.0);
}
