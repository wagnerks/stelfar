#ifndef SFE_WAVES_GLSL
#define SFE_WAVES_GLSL
// The wind's waves (engine/src/renderModule/WaterWaves.h), summed as WaterWaves::at sums them: the same trains, the same
// heights by the fetch, in floats the same way, so the surface drawn is the one what floats rides. Include after the
// water block `water` (SFE_WATER_PARAMS).

const float kSfeFirstFetch = 5.0; // WaterWaves::kFirstFetch

float sfeWaveHeightOf(int i) {
    return water.waveHeights[i >> 2][i & 3];
}

// How high a band is at `fetch` metres of open water (WaterWaves::amplitude).
float sfeWaveAmplitude(int band, float fetch) {
    float steps = clamp(log2(max(fetch, 1e-3) / kSfeFirstFetch), 0.0, float(SFE_WAVE_FETCH_STEPS - 1));
    int s0 = min(int(steps), SFE_WAVE_FETCH_STEPS - 1);
    int s1 = min(s0 + 1, SFE_WAVE_FETCH_STEPS - 1);
    float f = steps - float(s0);
    float under = clamp(fetch / kSfeFirstFetch, 0.0, 1.0);
    return (sfeWaveHeightOf(s0 * SFE_WAVE_BANDS + band) * (1.0 - f) + sfeWaveHeightOf(s1 * SFE_WAVE_BANDS + band) * f) * under;
}

// The surface's height over its still level at `p`, of the bands no shorter than `shortest` metres (the bands only
// shorten along the list).
float sfeWaveHeight(vec2 p, float fetch, float seconds, float shortest) {
    float height = 0.0;
    for (int b = 0; b < SFE_WAVE_BANDS; ++b) {
        vec4 band = water.waveBands[b];
        if (band.x <= 0.0 || 6.2831853 / band.x < shortest) {
            break;
        }
        float a = sfeWaveAmplitude(b, fetch);
        if (a < 1e-5) {
            continue;
        }
        int first = int(band.z);
        int last = first + int(band.w);
        for (int t = first; t < last; ++t) {
            vec4 train = water.waveTrains[t];
            height += a * train.w * sin(train.x * p.x + train.y * p.y - band.y * seconds + train.z);
        }
    }
    return height;
}

// The surface's slope at `p` on x and z, each train faded out as it grows too short for the pixel to draw (`stepX`,
// `stepY`: how far the pixel reaches across the water each way, as waveSlope has it); what it fades gathers in
// `variance`, the slope the pixel would have had, as waveSlope's does.
vec2 sfeWaveSlope(vec2 p, float fetch, float seconds, vec2 stepX, vec2 stepY, inout float variance) {
    vec2 slope = vec2(0.0);
    for (int b = 0; b < SFE_WAVE_BANDS; ++b) {
        vec4 band = water.waveBands[b];
        if (band.x <= 0.0) {
            break;
        }
        float a = sfeWaveAmplitude(b, fetch);
        if (a < 1e-5) {
            continue;
        }
        float wavelength = 6.2831853 / band.x;
        int first = int(band.z);
        int last = first + int(band.w);
        for (int t = first; t < last; ++t) {
            vec4 train = water.waveTrains[t];
            vec2 dir = train.xy / band.x;
            float across = abs(dot(dir, stepX)) + abs(dot(dir, stepY));
            float fade = 1.0 - smoothstep(0.06, 0.2, across / wavelength);
            float h = a * train.w;
            float steep = h * band.x;
            variance += 0.5 * steep * steep * (1.0 - fade);
            if (fade > 0.0) {
                slope += train.xy * (h * cos(train.x * p.x + train.y * p.y - band.y * seconds + train.z) * fade);
            }
        }
    }
    return slope;
}

// The wakes (WaterWaves::wakesAt, worked out the same way): what goes through the water leaves Kelvin's waves behind
// it, along the track it went. Their height at `p` (x), of the waves no shorter than `shortest`, and their slope on x
// and z (yz), each wave faded out as it grows too short for the pixel to draw (`stepX`, `stepY`: zero for none), what
// it fades gathering in `variance`; and (w) how white the water churned behind its stern is there, the faster it went
// for its length the more.
const float kSfeCusp = 0.35355339;      // tan of the V's arms off the track
const float kSfeWakeSlowest = 0.3;      // m/s
const float kSfeWakeFade = 20.0;         // WaterWaves::kWakeFade
const float kSfeWakeSeconds = 24.0;     // WaterWaves::kWakeSeconds
const float kSfeWrap = 3600.0;

float sfeAgeOf(float seconds, float time) {
    float age = seconds - time;
    return age < 0.0 ? age + kSfeWrap : age;
}

float sfeWakeHeightOf(int i) {
    return water.wakeHeights[i >> 2][i & 3];
}

vec4 sfeWakes(vec2 p, float seconds, float shortest, vec2 stepX, vec2 stepY, inout float variance) {
    vec4 sum = vec4(0.0);
    for (int w = 0; w < SFE_WAKES; ++w) {
        vec4 box = water.wakeBoxes[w];
        int count = int(water.wakeHeads[w].x);
        if (count < 2 || p.x < box.x || p.y < box.y || p.x > box.z || p.y > box.w) {
            continue;
        }
        int base = w * SFE_WAKE_POINTS;
        float nearest = 1e30;
        int piece = 0;
        float along = 0.0;
        for (int i = 0; i + 1 < count; ++i) {
            vec2 a = water.wakePoints[base + i].xy;
            vec2 d = water.wakePoints[base + i + 1].xy - a;
            float long2 = dot(d, d);
            float f = long2 > 1e-8 ? clamp(dot(p - a, d) / long2, 0.0, 1.0) : 0.0;
            vec2 off = a + d * f - p;
            float d2 = dot(off, off);
            if (d2 < nearest) {
                nearest = d2;
                piece = i;
                along = f;
            }
        }
        vec4 a = water.wakePoints[base + piece];
        vec4 b = water.wakePoints[base + piece + 1];
        vec2 backDir = b.xy - a.xy;
        float pieceLong = length(backDir);
        if (pieceLong < 1e-4) {
            continue;
        }
        backDir /= pieceLong;
        float time = a.z - sfeAgeOf(a.z, b.z) * along;
        float speed = mix(a.w, b.w, along);
        float height = mix(sfeWakeHeightOf(base + piece), sfeWakeHeightOf(base + piece + 1), along);
        if (speed < kSfeWakeSlowest || height < 1e-5) {
            continue;
        }
        float age = sfeAgeOf(seconds, time);
        vec2 rel = p - mix(a.xy, b.xy, along);
        float past = dot(rel, backDir);
        if (!(piece == 0 && along <= 0.0 && past < 0.0) && !(piece + 2 == count && along >= 1.0 && past > 0.0)) {
            past = 0.0;
        }
        vec2 side = rel - backDir * past;
        float aside = length(side);
        side = aside > 1e-5 ? side / aside : vec2(-backDir.y, backDir.x);
        float len = water.wakeHeads[w].y;
        float back = speed * age + 0.5 * len + past;
        if (back <= 0.0) {
            continue;
        }
        // Churned white behind its stern, in a strip widening as it is left, gone in a few seconds.
        float stern = back - len;
        if (stern > 0.0) {
            float froude = speed / sqrt(9.81 * len);
            float wide = 0.06 * len + 0.15 * sqrt(stern);
            sum.w = max(sum.w, smoothstep(0.22, 0.5, froude) * exp(-age / 2.5) * smoothstep(0.0, 0.6, stern)
                * (1.0 - smoothstep(0.2 * wide, wide, aside)));
        }
        float k0 = 9.81 / (speed * speed);
        float wavelength = 6.2831853 / k0;
        float envelope = height * sqrt(len / (len + back)) * exp(-age / kSfeWakeFade)
            * (1.0 - smoothstep(kSfeWakeSeconds - 3.0, kSfeWakeSeconds, age)) * smoothstep(0.0, 0.5 * len, back)
            * smoothstep(kSfeWakeSlowest, 2.0 * kSfeWakeSlowest, speed);
        if (piece + 2 == count && along >= 1.0 && past > 0.0) {
            envelope *= exp(-past * past / 4.0);
        }
        float outside = aside - kSfeCusp * back;
        if (outside > 0.0) {
            float width = 0.2 * pow(wavelength * wavelength * back, 1.0 / 3.0) + 0.1;
            envelope *= exp(-outside * outside / (width * width));
        }
        if (envelope < 1e-5) {
            continue;
        }
        float airy = clamp(pow(max(k0 * back, 1e-3), -1.0 / 3.0), 0.05, 1.0);
        float ratio = min(aside / max(back, 1e-4), kSfeCusp);
        float root = sqrt(max(1.0 - 8.0 * ratio * ratio, 0.0));
        vec2 tans = vec2(2.0 * ratio / (1.0 + root), (1.0 + root) / (4.0 * max(ratio, 1e-3)));
        for (int s = 0; s < 2; ++s) {
            float t = tans[s];
            float sec2 = 1.0 + t * t;
            float sec = sqrt(sec2);
            float k = k0 * sec2;
            float phase = k * (back - aside * t) / sec;
            vec2 kv = backDir * (k / sec) - side * (k * t / sec);
            float bend = sec * (1.0 + 2.0 * t * t - ratio * t * (5.0 + 6.0 * t * t));
            float waveLong = 6.2831853 / max(k, 1e-6);
            float kept = shortest > 0.0 ? smoothstep(shortest, 1.5 * shortest, waveLong) : 1.0;
            float h = 0.5 * envelope * inversesqrt(max(abs(bend), airy)) * kept;
            float across = (abs(dot(kv, stepX)) + abs(dot(kv, stepY))) / max(k, 1e-6);
            float fade = 1.0 - smoothstep(0.06, 0.2, across / waveLong);
            float steep = h * k;
            variance += 0.5 * steep * steep * (1.0 - fade);
            if (h * fade < 1e-6) {
                continue;
            }
            sum.x += h * fade * cos(phase);
            sum.yz -= kv * (h * fade * sin(phase));
        }
    }
    return sum;
}
#endif
