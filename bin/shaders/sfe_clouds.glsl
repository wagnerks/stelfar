#ifndef SFE_CLOUDS_GLSL
#define SFE_CLOUDS_GLSL

// The sky's clouds as a body of cloud in a shell round the earth, from `base` to `base + thickness` metres up, a ray
// marched through it: what the eye sees of them comes from where they are and how the sun reaches them, so they are
// whole from any side and at any distance, seen from under as from afar, and the weather's cover makes heaps of them,
// a deck or a storm's towers out of one field. Their shapes from noise (scripts/cloud_noise.py): a map of where over
// the land they are and of what kind, a volume of heaps and one of the billows that wear a heap's edge away. Their
// colour is the painted sky's (sfeCloudTones): a lit white, a shade in the sky's own blue, in bands, a ray's light
// being worked out as a real cloud's is and then laid on that palette. Numbers: SkyParams::clouds (Params "Clouds").
// Needs sfe_sky.glsl first.

const float kSfeEarthRadius = 6360e3;

// The layer the clouds are in this frame.
struct SfeCloudLayer {
    vec3 eye;
    float base;   // metres up their bases are
    float height; // metres from a base up to the top of the tallest
    float cover;  // the weather's cloud cover
    float storm;  // how stormy
    float deck;   // how far they have run together into one deck (sfeSkyColours)
    vec2 drift;   // metres the wind has carried them
    vec2 way;     // the way the wind blows, along which they are drawn out
};

SfeCloudLayer sfeCloudLayer(vec3 eye, float cover, float storm, float deck, vec2 drift, vec4 c[10]) {
    SfeCloudLayer l;
    l.eye = eye;
    l.base = c[0].x;
    // Thicker as they run together into a deck, thicker still in a storm.
    l.height = c[0].y + deck * c[9].y + storm * c[0].z;
    l.cover = cover;
    l.storm = storm;
    l.deck = deck;
    l.drift = drift * c[5].w;
    l.way = normalize(-drift + vec2(1e-3, 0.0));
    return l;
}

// Where `xz` is in the clouds' own pattern: carried by the wind and drawn out along it.
vec2 sfeCloudPlace(vec2 xz, SfeCloudLayer l, float stretch) {
    vec2 at = xz + l.drift;
    return vec2(dot(at, l.way) / stretch, dot(at, vec2(-l.way.y, l.way.x)));
}

float sfeRemap01(float x, float from, float to) {
    return clamp((x - from) / max(to - from, 1e-4), 0.0, 1.0);
}

// Metres up a point `along` metres from the eye along a ray of height `mu` (its sine) is, over the round earth: stable
// in floats, where the sphere's radius left as it is would lose the metres.
float sfeHeightAlong(float eyeHeight, float mu, float along) {
    float flat2 = along * along * (1.0 - mu * mu);
    float up = eyeHeight + along * mu;
    return up + flat2 / (sqrt(flat2 + (kSfeEarthRadius + up) * (kSfeEarthRadius + up)) + kSfeEarthRadius + up);
}

// Metres along a ray of height `mu` from `h` metres up to where it leaves a sphere `r` metres up round the earth, from
// inside it (h < r), in a form that keeps its precision.
float sfeShellExit(float h, float mu, float r) {
    float b = (kSfeEarthRadius + h) * mu;
    float c = (r - h) * (2.0 * kSfeEarthRadius + r + h);
    float s = sqrt(b * b + c);
    return b > 0.0 ? c / (b + s) : s - b;
}

// Metres along a ray of height `mu` from `h` metres up to where it meets a sphere `r` metres up from outside it
// (h > r), or -1 where it passes over.
float sfeShellEnter(float h, float mu, float r) {
    float b = (kSfeEarthRadius + h) * mu;
    float c = (h - r) * (2.0 * kSfeEarthRadius + r + h);
    float disc = b * b - c;
    if (b >= 0.0 || disc < 0.0) {
        return -1.0;
    }
    return c / (-b + sqrt(disc));
}

// Where a ray from the eye along `dir` is in the layer: from x to y metres along it, none where y <= x. No further
// than `reach`; a ray down into the ground none.
vec2 sfeCloudSpan(SfeCloudLayer l, vec3 dir, float reach) {
    float h = l.eye.y;
    float mu = dir.y;
    float top = l.base + l.height;
    vec2 span;
    if (h < l.base) {
        if (sfeShellEnter(h, mu, 0.0) > 0.0) {
            return vec2(0.0, -1.0);
        }
        span = vec2(sfeShellExit(h, mu, l.base), sfeShellExit(h, mu, top));
    } else if (h < top) {
        float down = sfeShellEnter(h, mu, l.base);
        span = vec2(0.0, down > 0.0 ? down : sfeShellExit(h, mu, top));
    } else {
        float into = sfeShellEnter(h, mu, top);
        if (into < 0.0) {
            return vec2(0.0, -1.0);
        }
        float down = sfeShellEnter(h, mu, l.base);
        span = vec2(into, down > 0.0 ? down : into + 2.0 * l.height / max(-mu, 0.05));
    }
    span.y = min(span.y, reach);
    return span;
}

// How much of the column of the layer over `xz` is cloud (x), of what kind (y: 0 a flat low sheet, 1 a tall heap) and
// how tall it grows there against the tallest of its kind (z): clouds side by side not all of one height, a deck
// thicker and darker in places.
vec3 sfeCloudColumn(sampler2D weather, vec2 xz, SfeCloudLayer l, vec4 c[10]) {
    vec2 place = sfeCloudPlace(xz, l, c[8].z);
    vec4 w = textureLod(weather, place / c[0].w, 0.0);
    float pattern = mix(w.r, w.b, 0.3);
    // The map's columns past a threshold that falls as the weather's cover grows; in fair weather none of them whole,
    // so the heaps' own shapes part them; running together into a deck, every one whole.
    float cover = clamp((pattern - (1.0 - pow(l.cover, c[7].y) * c[2].x)) * c[2].y, 0.0, 1.0);
    cover = mix(cover * c[6].w, c[7].x, l.deck);
    float kind = clamp(w.g + c[6].y, 0.0, 1.0);
    // Running together into a deck they flatten into a sheet; in a storm they tower.
    kind = mix(kind, c[2].z, l.deck * (1.0 - l.storm));
    // A storm's towers stand where the map is thickest, over a deck between them.
    kind = mix(kind, 1.0, l.storm * smoothstep(0.35, 0.75, pattern));
    vec4 v = textureLod(weather, place / (c[0].w * c[8].y), 0.0);
    return vec3(cover, kind, mix(c[8].x, 1.0, v.b));
}

// How thick the cloud is at `p`, `height` metres up, in a column `column` (sfeCloudColumn): 0 none, 1 its thickest;
// `up` how far up its own height it is there (0 its base, 1 its top). `fine` with the billows that wear its edge.
float sfeCloudAt(sampler3D shape, sampler3D detail, vec3 p, float height, vec3 column, bool fine, SfeCloudLayer l, vec4 c[10], out float up) {
    float tall = l.height * mix(0.3, 1.0, column.y) * column.z;
    up = (height - l.base) / max(tall, 1.0);
    if (up <= 0.0 || up >= 1.0 || column.x <= 0.0) {
        return 0.0;
    }
    // A flat base and a round top: the tall kinds full most of the way up, the flat ones only low down.
    float profile = smoothstep(0.0, 0.15, up) * (1.0 - smoothstep(mix(0.2, 0.65, column.y), 1.0, up));
    vec3 at = vec3(sfeCloudPlace(p.xz, l, sqrt(c[8].z)), height) / c[1].x;
    vec4 n = textureLod(shape, at, 0.0);
    // Perlin-Worley dilated by the Worley lumps: heaps piled of round lumps.
    float lumps = n.g * 0.625 + n.b * 0.25 + n.a * 0.125;
    float heap = sfeRemap01(n.r, lumps - 1.0, 1.0);
    float d = sfeRemap01(heap * profile, 1.0 - column.x, 1.0) * column.x;
    if (fine && d > 0.0) {
        vec3 e = textureLod(detail, vec3(sfeCloudPlace(p.xz + l.drift * 0.4, l, 1.0), height) / c[1].y, 0.0).rgb;
        float wear = dot(e, vec3(0.625, 0.25, 0.125));
        // Wisps under a heap, billows over it.
        wear = mix(1.0 - wear, wear, clamp(up * 6.0, 0.0, 1.0));
        d = sfeRemap01(d, wear * c[1].z, 1.0);
    }
    // Solid a little way in from its edge, as a painted one is, not thinning out over its whole breadth: crisp over, soft
    // under, where a painted one melts into the sky.
    return sfeRemap01(d, 0.0, c[6].z * mix(c[8].w, 1.0, smoothstep(0.0, 0.45, up)));
}

// Henyey-Greenstein, 1 for light scattered evenly.
float sfeCloudPhase(float cosine, float g) {
    float g2 = g * g;
    return (1.0 - g2) / pow(max(1.0 + g2 - 2.0 * g * cosine, 1e-4), 1.5);
}

// The light at a sample in the painted tones: the sun's through what stands between them, the sky's through the cloud
// over it (`sky`, 1 none over it), in bands.
vec3 sfeCloudPaint(float sun, float sky, float cosine, float deck, SfeCloudTones t, vec4 c[10]) {
    float light = sun * c[4].z * mix(1.0, sfeCloudPhase(cosine, 0.3), 0.4) + mix(c[4].y, c[4].x, sky);
    float tone = clamp(light, 0.0, 1.0);
    float bands = smoothstep(c[3].x - 0.04, c[3].x + 0.04, tone) * 0.55 + smoothstep(c[3].y - 0.04, c[3].y + 0.04, tone) * 0.45;
    // What the sun reaches takes its colour: warm at sunset.
    float sunGrey = dot(t.lightColour, vec3(0.2126, 0.7152, 0.0722));
    vec3 warm = sunGrey > 1e-4 ? t.lightColour / sunGrey : vec3(1.0);
    vec3 lit = t.lit * mix(vec3(1.0), warm, c[7].w * clamp(sun, 0.0, 1.0));
    // Its shade the sky's own blue, as bright against the lit side as a painter keeps it: mixed from the white and a dark
    // blue it only went grey.
    float litGrey = dot(lit, vec3(0.2126, 0.7152, 0.0722));
    float shadeGrey = dot(t.shade, vec3(0.2126, 0.7152, 0.0722));
    // Under a deck, where no sun lights them, their shade as dark as the deck's is.
    vec3 shade = mix(t.shade / max(shadeGrey, 1e-5) * litGrey * c[9].x, t.shade, deck);
    // In bands where the sun lights them; smooth under a deck, where no sun draws an edge between light and shade.
    vec3 colour = mix(shade, lit, mix(bands, tone, mix(c[3].z, 1.0, deck)));
    // Its thin edge towards the sun glows.
    return colour + t.lightColour * sun * pow(max(cosine, 0.0), 8.0) * c[3].w * 0.15;
}

// The clouds along `dir`: rgb their colour as much as they hide what is behind (premultiplied), a how much they hide.
// `jitter` 0..1 where along its first step a ray begins, a new one each frame; `steps` along it. `full` the light
// worked out towards the sun and the billows read; without, the light from how high up a heap a sample is (the water's
// reflection: sfeCloudsSeen).
vec4 sfeCloudMarch(sampler3D shape, sampler3D detail, sampler2D weather, vec3 dir, float jitter, int steps, bool full,
                   SfeCloudLayer l, SfeCloudTones t, vec3 skyColour, vec4 c[10]) {
    vec2 span = sfeCloudSpan(l, dir, c[2].w);
    if (span.y <= span.x) {
        return vec4(0.0);
    }
    float ds = (span.y - span.x) / float(steps);
    float cosine = dot(dir, t.toLight);
    float extinction = c[1].w;
    // Towards the light: a few samples further and further apart, the nearer two with the billows.
    const float kLightAt[6] = float[](0.02, 0.06, 0.13, 0.25, 0.45, 0.8);
    const float kLightSpan[6] = float[](0.04, 0.05, 0.09, 0.15, 0.25, 0.42);
    // And up, for the sky's light: three samples over the layer's height.
    const float kOverAt[3] = float[](0.06, 0.25, 0.6);
    const float kOverSpan[3] = float[](0.12, 0.28, 0.6);
    float through = 1.0;
    vec3 colour = vec3(0.0);
    for (int i = 0; i < steps; ++i) {
        float along = span.x + ds * (float(i) + jitter);
        vec3 p = l.eye + dir * along;
        float height = sfeHeightAlong(l.eye.y, dir.y, along);
        vec3 column = sfeCloudColumn(weather, p.xz, l, c);
        if (column.x <= 0.0) {
            continue;
        }
        float up;
        float d = sfeCloudAt(shape, detail, p, height, column, full, l, c, up);
        if (d <= 0.0) {
            continue;
        }
        float sun;
        float sky;
        if (full) {
            // As far as the same share of the layer: a storm's towers are looked through further.
            float reach = c[5].y * l.height / max(c[0].y, 1.0);
            float depth = 0.0;
            for (int j = 0; j < 6; ++j) {
                float r = kLightAt[j] * reach;
                vec3 q = p + t.toLight * r;
                float qHeight = height + t.toLight.y * r;
                float qUp;
                depth += sfeCloudAt(shape, detail, q, qHeight, sfeCloudColumn(weather, q.xz, l, c), j < 2, l, c, qUp) * kLightSpan[j] * reach;
            }
            float od = depth / reach * c[7].z;
            // Beer's law, with the light scattered more than once in the cloud kept a while longer.
            sun = max(exp(-od), exp(-od * 0.25) * 0.7);
            // And the sky's from over it, through the cloud there: a heap's top in it, its base under all of it, a deck
            // lighter where it is thin and darker where it is thick.
            float over = 0.0;
            for (int j = 0; j < 3; ++j) {
                float r = kOverAt[j] * l.height;
                vec3 q = p + vec3(0.0, r, 0.0);
                float qUp;
                over += sfeCloudAt(shape, detail, q, height + r, sfeCloudColumn(weather, q.xz, l, c), false, l, c, qUp) * kOverSpan[j] * l.height;
            }
            sky = exp(-over / l.height * c[9].z);
        }
        else {
            sun = up * up;
            sky = up;
        }
        vec3 col = sfeCloudPaint(sun, sky, cosine, l.deck, t, c);
        // A storm's bases dark.
        col *= 1.0 - c[6].x * l.storm * (1.0 - up);
        // A far one fades into the sky behind it.
        col = mix(col, skyColour, 1.0 - exp(-along / c[4].w));
        float a = 1.0 - exp(-d * extinction * ds);
        colour += through * a * col;
        through *= 1.0 - a;
        if (through < 0.01) {
            break;
        }
    }
    float hides = 1.0 - through;
    if (through < 0.01) {
        colour /= hides;
        hides = 1.0;
    }
    return vec4(colour, hides);
}

// The clouds as a reflection sees them: coarse, a few steps, the light from how high up a heap a sample is.
vec4 sfeCloudsSeen(sampler3D shape, sampler2D weather, sampler2D skyLut, vec3 eye, vec3 dir, vec3 toSun, vec3 sunColor,
                   float brightness, float coverage, float storm, vec2 drift, vec4 paint[13], vec4 c[10]) {
    if (dir.y < -0.01) {
        return vec4(0.0);
    }
    SfeSkyColours colours = sfeSkyColours(skyLut, dir, toSun, brightness, coverage, paint);
    SfeCloudTones tones = sfeCloudTones(colours, toSun, sunColor, brightness, paint);
    SfeCloudLayer layer = sfeCloudLayer(eye, coverage, storm, colours.deck, drift, c);
    vec3 skyColour = mix(colours.horizon, colours.zenith, pow(smoothstep(-0.02, paint[5].w, dir.y), 0.8));
    return sfeCloudMarch(shape, shape, weather, dir, 0.5, 12, false, layer, tones, skyColour, c);
}

#endif
