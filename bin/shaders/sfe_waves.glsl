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
#endif
