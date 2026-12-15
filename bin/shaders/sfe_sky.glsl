#ifndef SFE_SKY_GLSL
#define SFE_SKY_GLSL

// The outdoor sky: single-scattering atmosphere, a cloud layer and the sun disk. The atmosphere itself is computed
// on the CPU by renderModule/Atmosphere.cpp and looked up here.

// Mirrors SFE::Render::SkyParams. std140.
#define SFE_SKY_PARAMS \
    mat4 invViewProj;  /* the inverse of the projection by the camera's turn alone: a point from the eye */ \
    vec4 toSun;        /* xyz towards the sun, w cloud coverage */ \
    vec4 sunColor;     /* rgb sun radiance reaching the ground, w seconds for the cloud drift */ \
    vec4 cameraPos;    /* xyz, w sky brightness per unit of sun */ \
    vec4 wind;         /* xz the direction the wind blows along, y its strength, w how painted the sky is (Graphics/painted sky) */ \
    vec4 paint[13];    /* the painted sky's look, Params "Painted sky" (Atmosphere.cpp, paint): 0 the day's zenith rgb and its share, 1 the day's horizon rgb and its share, 2 the night's zenith rgb and the zenith's gain, 3 the night's horizon rgb and the horizon's gain, 4 the sun's disk in degrees, its glow, its haze, the stars, 5 a cloud's lit gain, its shade's gain, the veils, the sweep's height, 6 a cloud's lit white and its shade's violet, 7 the veils' edge and softness, the high veil's grey, the lower's lit share, 8 the deck's cover from and to, its brightness and a storm's, 9 the veils' stretch, the deck's lumps, how far the sky behind the clouds goes grey, 10 the stars' size in degrees, their glow, their twinkle and its pace, 11 shooting stars a minute and the degrees one crosses, comets an hour and the degrees one crosses, 12 a cloud's shade and lit under the deck against its grey, how far that shade goes to slate, and w how stormy the sky is (the scene's SkyComponent::storm, not a number of the group) */ \
    vec4 clouds[10];   /* the clouds marched through their layer (sfe_clouds.glsl), Params "Clouds" (Atmosphere.cpp, clouds): 0 their bases' height, their thickness, a storm's more, the weather map's tile, all in metres, 1 the heaps' tile and the billows' in metres, how deep the billows wear, the light a metre takes, 2 how fast and how sharply the cover spreads, the kind an overcast goes to, metres a ray looks, 3 the light the shade steps up at and the middle tone does, the smooth shading left, the silver edge, 4 the sky's light at a top and at a base, the sun's, metres a far one fades over, 5 level sheets the clouds are read on at the least, metres towards the sun, metres apart at most a ray's reads are on finer sheets between them, the wind's, 6 a storm's dark bases, the kind added, how thick a cloud is where it is whole, the most of a column fair weather covers, 7 the most a deck covers, how the threshold follows the cover, the light's depth through a whole reach, how far the sun tints, 8 the least a cloud grows of its kind's tallest and that pattern's tile against the map's, how many times longer along the wind than across they are drawn out, how much softer a base is than a top, 9 how bright a fair cloud's shade is against its lit side, metres a deck is thicker, how dark the sky's light is under a whole layer's height of cloud, the most finer sheets in a slab */

// The sky's radiance towards `dir` for this frame's sun, per unit of sky brightness, from the texture
// Atmosphere::skyTexture bakes: marching the atmosphere for every pixel cost a pass as much as all its other work.
vec3 sfeSkyRadiance(sampler2D skyLut, vec3 dir) {
    dir = normalize(dir);
    vec2 uv = vec2(atan(dir.z, dir.x) / 6.2831853 + 0.5, sqrt(clamp(dir.y, 0.0, 1.0)));
    return textureLod(skyLut, uv, 0.0).rgb;
}

// How far the wind has carried the cloud layer, in metres: the layer moves the way the wind blows (the pattern is read
// at the point minus this). A few metres a second, as real clouds a mile up go: slow enough that they drift.
vec2 sfeCloudDrift(vec4 wind, float seconds) {
    return -wind.xz * (2.5 + 8.0 * wind.y) * seconds;
}

// A hash of a cell of a 3D grid, as sfeCellHash is of a 2D one.
uint sfeCellHash3(ivec3 cell) {
    return sfeCellHash(ivec2(cell.x * 73856093 ^ cell.z * 83492791, cell.y * 19349663 + cell.z));
}

// The stars: points scattered evenly over the sky, one at most to each cell of a grid in space that the sky's sphere
// cuts through (a grid in latitude and longitude drew them twice as wide as tall, and stretched them at the zenith),
// each a round dot `look.x` degrees across with a soft edge and, the brighter ones, a faint glow round it (`look.y`),
// white to a little blue or warm, twinkling by `look.z` at about `look.w` times a second, each at its own pace. The
// whole field turns with the sun, so the night sky wheels over the night the way the real one does.
vec3 sfeStars(vec3 dir, vec3 toSun, float seconds, vec4 look) {
    if (dir.y < -0.02) {
        return vec3(0.0);
    }
    // Turned by where the sun stands, so the stars keep their places against it rather than against the ground.
    float turn = atan(toSun.z, toSun.x);
    float c = cos(turn);
    float sn = sin(turn);
    vec3 d = normalize(vec3(dir.x * c - dir.z * sn, dir.y, dir.x * sn + dir.z * c));
    const float kCells = 26.0;
    vec3 p = d * kCells;
    ivec3 base = ivec3(floor(p));
    float size = radians(max(look.x, 0.005)) * 0.5;
    vec3 light = vec3(0.0);
    for (int z = -1; z <= 1; ++z) {
        for (int y = -1; y <= 1; ++y) {
            for (int x = -1; x <= 1; ++x) {
                ivec3 cell = base + ivec3(x, y, z);
                uint h = sfeCellHash3(cell);
                float lit = float(h & 0xffu) / 255.0;
                if (lit < 0.5) {
                    continue;
                }
                vec3 at = (vec3(cell) + vec3(float((h >> 8) & 0xffu), float((h >> 16) & 0xffu), float((h >> 24) & 0xffu)) / 255.0) / kCells;
                float far = length(at);
                // Only a cell's point that lies in a shell a cell thick round the sphere: the stars as many everywhere.
                if (abs(far - 1.0) > 0.5 / kCells) {
                    continue;
                }
                vec3 s = at / far;
                float off = length(d - s);
                if (off > size * 8.0) {
                    continue;
                }
                uint g = sfeCellHash3(cell + ivec3(17, 5, 11));
                // Most faint, a few bright.
                float bright = pow((lit - 0.5) / 0.5, 2.5);
                float pace = 0.6 + 0.8 * float(g & 0xffu) / 255.0;
                float phase = float((g >> 8) & 0xffu) / 255.0 * 6.2831853;
                float twinkle = 1.0 - look.z * (0.5 + 0.5 * sin(seconds * look.w * pace * 6.2831853 + phase))
                    * (0.5 + 0.5 * sin(seconds * look.w * pace * 2.7 + phase * 1.7));
                float core = exp(-off * off / (size * size));
                float glow = exp(-off * off / (size * size * 18.0)) * look.y * bright;
                float tint = float((g >> 16) & 0xffu) / 255.0;
                vec3 colour = tint < 0.3 ? vec3(0.8, 0.88, 1.0) : tint > 0.85 ? vec3(1.0, 0.9, 0.75) : vec3(0.95, 0.96, 1.0);
                light += colour * (core * (0.25 + 0.75 * bright) + glow) * twinkle;
            }
        }
    }
    return light;
}

// One kind of streak across the night sky, a shooting star or a comet: at `rate` a second on the whole, each crossing
// `span` radians in `life` seconds, its tail `tail` of the span, `width` radians across, of `colour`, a bright head
// glowing `head` times its tail. Where one starts and which way it goes is the hash of its moment (`salt` the kind's own).
vec3 sfeStreak(vec3 dir, float seconds, float rate, float span, float life, float tail, float width, float head, vec3 colour, int salt) {
    if (rate <= 0.0 || dir.y < -0.02) {
        return vec3(0.0);
    }
    float slot = life * 1.5;
    float now = floor(seconds / slot);
    vec3 light = vec3(0.0);
    for (int k = -1; k <= 0; ++k) {
        float s = now + float(k);
        uint h = sfeCellHash(ivec2(int(s), salt));
        if (float(h & 0xffffu) / 65535.0 > rate * slot) {
            continue;
        }
        uint g = sfeCellHash(ivec2(int(s), salt + 7919));
        float start = s * slot + float((h >> 16) & 0xffu) / 255.0 * (slot - life);
        float t = (seconds - start) / life;
        if (t < 0.0 || t > 1.0) {
            continue;
        }
        // Where it starts: anywhere round, 20 to 65 degrees up; which way: down the sky and across, never up.
        float around = float(g & 0xffu) / 255.0 * 6.2831853;
        float up = radians(20.0 + 45.0 * float((g >> 8) & 0xffu) / 255.0);
        vec3 from = vec3(cos(around) * cos(up), sin(up), sin(around) * cos(up));
        vec3 east = normalize(cross(vec3(0.0, 1.0, 0.0), from));
        vec3 down = normalize(cross(from, east));
        float heading = radians(25.0 + 130.0 * float((g >> 16) & 0xffu) / 255.0);
        vec3 way = normalize(east * cos(heading) + down * sin(heading));
        vec3 side = cross(from, way);
        // Along its great circle from where it started, and off it.
        float along = atan(dot(dir, way), dot(dir, from));
        float off = dot(dir, side);
        if (dot(dir, from) < 0.0 || abs(off) > width * 6.0) {
            continue;
        }
        float at = t * span;
        float behind = at - along;
        float trailLength = tail * span * min(t * 3.0, 1.0);
        float line = exp(-off * off / (width * width));
        float trail = behind >= 0.0 && behind <= trailLength ? pow(1.0 - behind / max(trailLength, 1e-4), 1.5) : 0.0;
        float glow = exp(-(off * off + behind * behind) / (width * width * 4.0)) * head;
        // In and out over its life, brightest a little after it starts.
        float shown = smoothstep(0.0, 0.15, t) * (1.0 - smoothstep(0.6, 1.0, t));
        light += colour * (line * trail + glow) * shown;
    }
    return light;
}

// A flat thin layer of cloud high above the clouds, from the layer's texture (NoiseTextures::cloudLayer) stretched along `way`: how much of the sky it veils.
float sfeCloudVeil(sampler2D clouds, vec3 dir, float height, vec2 way, float stretch, float tile, vec2 drift, float from, float to) {
    vec2 at = dir.xz * (height / dir.y) + drift;
    vec2 q = vec2(dot(at, way) / stretch, dot(at, vec2(-way.y, way.x)));
    vec3 c = textureLod(clouds, q / tile, 2.5).rgb;
    return smoothstep(from, to, c.r * 0.85 + c.g * 0.15);
}

// The painted sky's colours towards `dir` (its zenith's and its horizon's there), how far it is night, how far its clouds
// have run together into a deck and how far the sky behind them has gone to the deck's grey.
struct SfeSkyColours {
    vec3 zenith;
    vec3 horizon;
    vec3 deckGrey;
    float night;
    float deck;
    float behind;
};

SfeSkyColours sfeSkyColours(sampler2D skyLut, vec3 dir, vec3 toSun, float brightness, float coverage, vec4 paint[13]) {
    dir = normalize(dir);
    vec3 around = normalize(vec3(dir.x, 0.0, dir.z) + vec3(1e-4, 0.0, 0.0));
    vec3 horizon = sfeSkyRadiance(skyLut, normalize(around + vec3(0.0, 0.04, 0.0))) * brightness;
    vec3 zenith = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0)) * brightness;
    float night = clamp((0.06 - toSun.y) / 0.16, 0.0, 1.0);
    // A painted sky is a clean blue overhead, however murky the real one is with a low sun: the real zenith's
    // brightness, in the blue a picture book would use -- a deep one at night.
    float greyZenith = dot(zenith, vec3(0.2126, 0.7152, 0.0722));
    // And bright by day whatever the hour: a low sun darkens the real sky long before a painter's does.
    greyZenith = mix(greyZenith, max(greyZenith, 0.1 * brightness), 1.0 - night);
    vec3 paintedBlue = mix(paint[0].rgb, paint[2].rgb, night);
    zenith = mix(zenith, paintedBlue * greyZenith * paint[2].w, paint[0].w);
    // The horizon a paler blue, except towards a low sun, where the warm glow of the real one is what a painter keeps:
    // with the sun high the real horizon under it is only a white haze, and the painted blue goes all round.
    float greyHorizon = dot(horizon, vec3(0.2126, 0.7152, 0.0722));
    greyHorizon = mix(greyHorizon, max(greyHorizon, 0.12 * brightness), 1.0 - night);
    vec2 sunAround = normalize(toSun.xz + vec2(1e-4));
    float sunSide = pow(max(dot(around.xz, sunAround), 0.0), 2.0) * (1.0 - night) * (1.0 - smoothstep(0.12, 0.4, toSun.y));
    vec3 paleBlue = mix(paint[1].rgb, paint[3].rgb, night);
    horizon = mix(horizon, paleBlue * greyHorizon * paint[3].w, paint[1].w * (1.0 - 0.75 * sunSide));
    // Overcast: past fair weather the clouds grow and run together into one deck over the whole sky (sfeSpriteLayer, `cover
    // growth`), dull with the sun lost behind them, darker the thicker; their colour from the deck's grey, as bright as the
    // sky was. The sky behind them goes only `grey behind` of the way to that grey, a high sheet seen where they still part,
    // so the sky is covered by clouds rather than greying; the horizon, all haze under a deck, the whole way.
    float deck = smoothstep(paint[8].x, max(paint[8].y, paint[8].x + 1e-3), coverage);
    float behind = deck * paint[9].z;
    vec3 deckGrey = vec3(dot(mix(zenith, horizon, 0.55), vec3(0.2126, 0.7152, 0.0722))) * vec3(0.93, 0.95, 1.0)
        * mix(paint[8].z, paint[8].z * paint[8].w, smoothstep(paint[8].y, 1.0, coverage));
    zenith = mix(zenith, deckGrey * 0.92, behind);
    horizon = mix(horizon, deckGrey * 1.08, deck);
    SfeSkyColours c;
    c.zenith = zenith;
    c.horizon = horizon;
    c.deckGrey = deckGrey;
    c.night = night;
    c.deck = deck;
    c.behind = behind;
    return c;
}

// What lights a painted cloud under this sky and how it is coloured: its lit side, its shade and the darkest it shows in
// fair weather.
struct SfeCloudTones {
    vec3 lit;
    vec3 shade;
    vec3 under;
    vec3 toLight;
    vec3 lightColour;
};

SfeCloudTones sfeCloudTones(SfeSkyColours c, vec3 toSun, vec3 sunColor, float brightness, vec4 paint[13]) {
    vec3 zenith = c.zenith;
    vec3 horizon = c.horizon;
    vec3 deckGrey = c.deckGrey;
    float night = c.night;
    float deck = c.deck;
    // What lights them: the sun by day, the moon by night.
    vec3 toLight = night > 0.5 ? -toSun : toSun;
    // Under the deck the sun does not reach them.
    vec3 lightColour = (night > 0.5 ? horizon * 3.5 + vec3(0.06, 0.07, 0.1) * brightness * 0.02 : sunColor) * (1.0 - deck);
    vec3 skyTone = mix(zenith, horizon, 0.55);
    float skyGrey = dot(skyTone, vec3(0.2126, 0.7152, 0.0722));
    // The shaded side the sky's own colour, a touch towards violet, as painted shade is.
    vec3 shade = skyTone * paint[5].y + vec3(0.04, 0.0, 0.1) * skyGrey * paint[6].w;
    // The lit side a warm white a little brighter than the sky round it, not the sun's full glare: a
    // painted cloud sits in its sky rather than burning out of it.
    vec3 lit = paint[6].rgb * skyGrey * paint[5].x + lightColour * 0.12;
    // The darkest a painted cloud shows in fair weather: a little into its lit side, not the shade's full violet.
    vec3 under = mix(shade, lit, 0.45);
    // Under a deck no sun reaches them and the deck is all their light: their lit side about its grey, their shade
    // under it, a cold slate, so heavy clouds hang dark under a lighter sky (and darker the darker the deck).
    float coverGrey = dot(deckGrey, vec3(0.2126, 0.7152, 0.0722));
    vec3 deckShade = coverGrey * paint[12].x * mix(vec3(1.0), vec3(0.84, 0.93, 1.16), paint[12].z);
    lit = mix(lit, vec3(coverGrey * paint[12].y), deck);
    shade = mix(shade, deckShade, deck);
    under = mix(under, deckShade, deck);
    SfeCloudTones t;
    t.lit = lit;
    t.shade = shade;
    t.under = under;
    t.toLight = toLight;
    t.lightColour = lightColour;
    return t;
}

// The sky painted, for the cartoon look: two colours and a clean sweep between them where the real one scatters, a
// sun and a moon drawn large enough to read, thin veils high up and, over all of it, `marched`: the clouds marched
// through their layer (sfe_clouds.glsl), premultiplied.
vec3 sfeCartoonSky(sampler2D skyLut, sampler2D clouds, vec4 marched, vec3 dir, vec3 toSun, vec3 sunColor, float brightness, float coverage, vec2 drift, float seconds, bool withSunDisk, vec4 paint[13]) {
    dir = normalize(dir);
    SfeSkyColours colours = sfeSkyColours(skyLut, dir, toSun, brightness, coverage, paint);
    vec3 zenith = colours.zenith;
    vec3 horizon = colours.horizon;
    float night = colours.night;
    float behind = colours.behind;
    vec3 sky = mix(horizon, zenith, pow(smoothstep(-0.02, paint[5].w, dir.y), 0.8));
    if (behind > 0.0 && dir.y > 0.0) {
        // Not flat: broad soft areas of it a little lighter or darker, as a painted overcast is, drifting with the wind.
        vec2 over = dir.xz * (2600.0 / max(dir.y, 0.05)) + drift * 0.6;
        float lump = textureLod(clouds, over / 26000.0, 4.0).r;
        sky *= mix(1.0, mix(1.0 - paint[9].y, 1.0 + paint[9].y * 0.8, smoothstep(0.25, 0.75, lump)), behind * smoothstep(0.0, 0.25, dir.y));
    }

    if (withSunDisk) {
        // Drawn several times the size of the real one, with a wide soft glow: a sun a child would draw.
        float cosSun = dot(dir, toSun);
        // Whole out to paint[4].x degrees from its middle, gone a fifth of that further out.
        float disk = smoothstep(cos(radians(paint[4].x * 1.2)), cos(radians(paint[4].x)), cosSun);
        float glow = pow(max(cosSun, 0.0), 60.0) * paint[4].y + pow(max(cosSun, 0.0), 8.0) * paint[4].z;
        sky += sunColor * (disk * 5.0 + glow) * step(0.0, dir.y + 0.02) * (1.0 - night) * (1.0 - behind);
    }
    if (night > 0.0) {
        // The sheet behind the clouds hides them, and the moon's disk with them: only its glow comes through.
        float seen = 1.0 - behind;
        sky += sfeStars(dir, toSun, seconds, paint[10]) * night * paint[4].w * seen;
        // Now and then a shooting star, and seldom a comet with a long glowing tail.
        sky += (sfeStreak(dir, seconds, paint[11].x / 60.0, radians(paint[11].y), 0.8, 0.6, 0.0012, 2.5, vec3(1.0, 0.97, 0.9), 17)
            + sfeStreak(dir, seconds, paint[11].z / 3600.0, radians(paint[11].w), 6.0, 0.7, 0.004, 3.0, vec3(0.82, 1.0, 0.95), 91))
            * night * step(0.0, dir.y) * min(paint[4].w * 10.0, 1.0) * seen;
        if (withSunDisk) {
            float cosMoon = dot(dir, -toSun);
            float disk = smoothstep(0.9989, 0.99915, cosMoon);
            float halo = pow(max(cosMoon, 0.0), 90.0) * 0.35 + pow(max(cosMoon, 0.0), 12.0) * 0.06;
            sky += vec3(1.0, 0.96, 0.82) * (disk * 1.6 * seen + halo * brightness * 0.05) * night * step(0.0, dir.y + 0.02);
        }
    }

    if (dir.y > 0.01 && coverage > 0.001) {
        SfeCloudTones tones = sfeCloudTones(colours, toSun, sunColor, brightness, paint);
        vec3 lit = tones.lit;
        vec3 shade = tones.shade;
        float skyGrey = dot(mix(zenith, horizon, 0.55), vec3(0.2126, 0.7152, 0.0722));
        // Two thin veils high up, each at its own height and going its own way, under the clouds.
        float veils = mix(0.45, 0.8, clamp(coverage, 0.0, 1.0)) * paint[5].z;
        float edge = paint[7].x;
        float soft = paint[7].y;
        float high = sfeCloudVeil(clouds, dir, 7200.0, vec2(0.8, 0.6), 4.0 * paint[9].x, 9000.0, drift * 0.55, edge, edge + soft) * veils * 0.45;
        sky = mix(sky, mix(lit, vec3(skyGrey) * 1.6, paint[7].z), high * smoothstep(0.02, 0.2, dir.y));
        float middle = sfeCloudVeil(clouds, dir, 3600.0, vec2(0.97, -0.24), 1.7 * paint[9].x, 16000.0, vec2(drift.y, -drift.x) * 0.3 + drift * 0.45, edge + 0.02, edge + 0.02 + soft * 0.93) * veils * 0.4;
        sky = mix(sky, mix(shade, lit, paint[7].w), middle * smoothstep(0.02, 0.16, dir.y));
    }
    // The clouds over all of it: the sun, the moon and the stars go behind them.
    return sky * (1.0 - marched.a) + marched.rgb;
}

// Everything above the ground along dir: the atmosphere, the clouds in front of it and, when asked, the sun disk.
vec3 sfeSky(sampler2D skyLut, sampler2D clouds, vec4 marched, vec3 dir, vec3 toSun, vec3 sunColor, float brightness, float coverage, vec2 drift, float seconds, bool withSunDisk, float cartoon, vec4 paint[13]) {
    // The painted sky instead, past halfway: the two are too different to blend into anything but mud.
    if (cartoon > 0.5) {
        return sfeCartoonSky(skyLut, clouds, marched, dir, toSun, sunColor, brightness, coverage, drift, seconds, withSunDisk, paint);
    }
    dir = normalize(dir);
    vec3 sky = sfeSkyRadiance(skyLut, dir) * brightness;

    if (withSunDisk) {
        float cosSun = dot(dir, toSun);
        // About half a degree across, with a soft limb.
        float disk = smoothstep(0.99996, 0.99999, cosSun);
        float glow = pow(max(cosSun, 0.0), 900.0) * 0.6;
        sky += sunColor * (disk * 40.0 + glow) * step(0.0, dir.y + 0.02);
    }

    // Night: the stars come out as the sun goes down, and the moon stands opposite it.
    float night = clamp((0.06 - toSun.y) / 0.16, 0.0, 1.0);
    if (night > 0.0) {
        sky += sfeStars(dir, toSun, 0.0, vec4(0.08, 0.0, 0.0, 0.0)) * night * 0.05;
        if (withSunDisk) {
            vec3 toMoon = -toSun;
            float cosMoon = dot(dir, toMoon);
            float disk = smoothstep(0.99965, 0.99985, cosMoon);
            float halo = pow(max(cosMoon, 0.0), 700.0) * 0.5;
            sky += vec3(0.95, 0.96, 1.0) * (disk * 2.5 + halo) * night * step(0.0, dir.y + 0.02);
        }
    }

    return sky * (1.0 - marched.a) + marched.rgb;
}

#endif
