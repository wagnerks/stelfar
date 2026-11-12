#ifndef SFE_SKY_GLSL
#define SFE_SKY_GLSL

// The outdoor sky: single-scattering atmosphere, a cloud layer and the sun disk. The atmosphere itself is computed
// on the CPU by renderModule/Atmosphere.cpp and looked up here.

// Mirrors SFE::Render::SkyParams. std140.
#define SFE_SKY_PARAMS \
    mat4 invViewProj;  \
    vec4 toSun;        /* xyz towards the sun, w cloud coverage */ \
    vec4 sunColor;     /* rgb sun radiance reaching the ground, w seconds for the cloud drift */ \
    vec4 cameraPos;    /* xyz, w sky brightness per unit of sun */ \
    vec4 wind;         /* xz the direction the wind blows along, y its strength, w how painted the sky is (Graphics/painted sky) */ \
    vec4 paint[23];    /* the painted sky's look, Params "Painted sky" (Atmosphere.cpp, paint): 0 the day's zenith rgb and its share, 1 the day's horizon rgb and its share, 2 the night's zenith rgb and the zenith's gain, 3 the night's horizon rgb and the horizon's gain, 4 the sun's disk in degrees, its glow, its haze, the stars, 5 a cloud's lit gain, its shade's gain, the veils, the sweep's height, 6 a cloud's lit white and its shade's violet, 7 the billows' bite, size, fine share and the heaps' shading, 8 the heaps' outline from and to, the veils' edge and softness, 9 the high veil's grey, the lower's lit share, the heaps' tile and height, 10 the deck's cover from and to, its brightness and a storm's, 11 the heaps' thinning from and gone (sines), the veils' stretch, the deck's lumps, 12 the stars' size in degrees, their glow, their twinkle and its pace, 13 shooting stars a minute and the degrees one crosses, comets an hour and the degrees one crosses, 14 the drawn clouds' stretch along the wind, their wisps, the wisps' stretch, the warp, 15 their lit rim, their underside, the layer's height, and whether the clouds are drawn (1) or heaps (0), 16 their bumps' flat underside, how far past the mass they reach, how unequal they are, and the small ones' size, 17 how many layers of them, the height from one to the next, the farthest's opacity and how far it goes to the sky's blue, 18 the near and the far layers' edge in pixels, how much of the sky shows through their thin, and how much less cover each layer further has, 19 whether the clouds are painted pictures (1), their size and spacing in metres and how many of the cells have one, 20 the near layer's height and the far one's, the far ones' size against the near ones' and how many of them, 21 a cloud's shade and lit under the deck against its grey, how far that shade goes to slate, and w how stormy the sky is (the scene's SkyComponent::storm, not a number of the group), 22 how much bigger the painted clouds grow closing into the deck, how far the sky behind them goes grey, the deck's ceiling's height and its tile in metres */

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

// The cloud layer's texture (scripts/cloud_texture.py): r where the clouds are, g the lumps they are piled from, b a
// finer curl over them. One tile covers this many metres, which the script's SIDE_METRES sets.
const float kSfeCloudTile = 27273.0;

// How high the clouds float, and how thick the layer is where a cloud is piled highest.
const float kSfeCloudHeight = 1400.0;
const float kSfeCloudThickness = 800.0;

// The cloud field at a point of the layer: below zero there is no cloud, and it grows towards the middle of one.
// `detail` is how much of the finest scale to take: none of it is all a shadow on the ground needs, and near the
// horizon, where the layer is seen almost edge on, it only compresses into a ripple.
float sfeCloudField(sampler2D clouds, vec2 xz, float coverage, vec2 drift, float detail) {
    vec3 baked = texture(clouds, (xz + drift) / kSfeCloudTile).rgb;
    // The baked field is flat, so the threshold is simply how much of the sky is left clear.
    float threshold = 1.0 - clamp(coverage, 0.0, 1.0);
    float lumps = mix(baked.g, baked.g * 0.8 + baked.b * 0.2, detail);
    // Deep inside the cloud the lumps cannot open it up again; at its edge they are what eats it away.
    return (baked.r - threshold) * 1.0 + (lumps - 0.42) * 0.95 + 0.04;
}

// How much of the sky a point of the layer hides, in [0, 1].
float sfeCloudDensity(sampler2D clouds, vec2 xz, float coverage, vec2 drift, float detail) {
    return smoothstep(0.0, 0.17, sfeCloudField(clouds, xz, coverage, drift, detail));
}

// How far a cloud stands above the bottom of the layer, in metres: thin and flat at the edges, piled high in the
// middle. This is what gives the layer a shape to catch the light on and a silhouette that bulges.
float sfeCloudTop(float field) {
    return smoothstep(-0.05, 0.5, field) * kSfeCloudThickness;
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

// How many steps the ray takes through the painted clouds. A water's reflection asks for fewer before it includes this.
#ifndef SFE_CLOUD_STEPS
#define SFE_CLOUD_STEPS 40
#endif

// The painted sky's heaped clouds, a volume: from how high to how high, how much the ray may cross, and how thick they are.
const float kSfePuffBase = 1100.0;
const float kSfePuffThickness = 1300.0; // the default of Painted sky/heap height, which sfePuffAt takes
const float kSfePuffPath = 16000.0;
const float kSfePuffTile = 13000.0;
// How much a point deep in a mass of cloud counts for, on a sky not nearly covered.
const float kSfePuffMost = -0.05;
// How much of the volume's own shading is left in the painted bands, 0 flat bands, 1 none; where the outline goes from nothing to whole.
const float kSfePuffVolume = 0.35;
const float kSfePuffOutlineFrom = 0.14;
const float kSfePuffOutlineTo = 0.5;
const float kSfePuffThick = 0.009;
// How dark what lies between a point and the light makes it.
const float kSfePuffShade = 0.0016;
// Metres the billows' solid covers, at its two sizes, and how much they eat into a cloud.
const float kSfeBillowTile = 3400.0;
const float kSfeBillowFine = 640.0;
const float kSfeBillowBite = 0.74;
// How much slower the billows go than the mass of a cloud: it turns over slowly as it goes.
const float kSfeBillowLag = 0.82;

// The billows' solid, in the alpha of the layer's texture (scripts/cloud_texture.py): slices of 126 x 126 texels with a texel
// of the far side round each, 16 to a row over 8 rows, wrapping every way. `at` in tiles, its z the slices'.
float sfeBillow(sampler2D clouds, vec3 at) {
    vec3 w = fract(at);
    float z = w.z * 128.0;
    float k = floor(z);
    float next = mod(k + 1.0, 128.0);
    vec2 inside = (w.xy * 126.0 + 1.0) / 128.0;
    vec2 a = (vec2(mod(k, 16.0), floor(k / 16.0)) + inside) / 16.0;
    vec2 b = (vec2(mod(next, 16.0), floor(next / 16.0)) + inside) / 16.0;
    return mix(textureLod(clouds, a, 0.0).a, textureLod(clouds, b, 0.0).a, z - k);
}

// How much cloud there is at `p`, `t` metres from the eye, 0..1: a mass from the layer's coarse field, flat under and domed
// over, its surface eaten into by billows at two sizes. `fine` 0 leaves out the smallest, which a ray towards the light has no
// need of; `bulge` how far out on a billow it is.
// `shape` the billows' bite, size and fine share (Painted sky, paint[7]); `heap` the heaps' tile and height in zw (paint[9]).
float sfePuffAt(sampler2D clouds, vec3 p, float coverage, vec2 drift, float t, float fine, vec4 shape, vec4 heap, out float bulge) {
    bulge = 0.5;
    float h = (p.y - kSfePuffBase) / heap.w;
    if (h <= 0.0 || h >= 1.0) {
        return 0.0;
    }
    vec3 coarse = textureLod(clouds, (p.xz + drift) / heap.z, clamp(log2(t / 9000.0), 0.0, 3.0)).rgb;
    // How deep inside a mass of cloud counts is capped until the sky is nearly covered: past that the lumps open it up, so a big
    // mass is a crowd of heaps with sky between them and not one slab.
    float most = mix(kSfePuffMost, 1.0, smoothstep(0.45, 0.9, coverage));
    float mass = min(coarse.r - (1.0 - clamp(coverage, 0.0, 1.0)), most) + (coarse.g - 0.42) * 0.95 - 0.02;
    if (mass < -0.16) {
        return 0.0;
    }
    float broad = textureLod(clouds, (p.xz + drift) / heap.z, 6.5).r - (1.0 - clamp(coverage, 0.0, 1.0)) + 0.06; 
    // A dome, not a cone: steep at its edge and round over the top, and as high as the broad mass under it is wide, so a small
    // cloud is a low heap and not a spire.
    float top = sqrt(smoothstep(-0.08, 0.2, mass)) * mix(0.22, 1.0, smoothstep(-0.05, 0.3, broad));
    float profile = smoothstep(0.0, 0.2, top - h) * smoothstep(0.0, 0.12, h);
    if (profile <= 0.0) {
        return 0.0;
    }
    vec3 q = vec3(p.x + drift.x * kSfeBillowLag, p.z + drift.y * kSfeBillowLag, p.y);
    float billow = sfeBillow(clouds, q / shape.y);
    if (fine > 0.5) {
        // The small billows only near enough to be seen: further they are smaller than a pixel and only sparkle.
        float near = 1.0 - smoothstep(3500.0, 9000.0, t);
        billow = mix(billow, billow * (1.0 - shape.z) + sfeBillow(clouds, q.yxz / (shape.y * (kSfeBillowFine / kSfeBillowTile)) + 0.37) * shape.z, near);
    }
    // Far off a billow is smaller than a pixel.
    billow = mix(billow, 0.55, smoothstep(14000.0, 26000.0, t));
    bulge = billow;
    return smoothstep(0.0, 0.14, profile - (1.0 - billow) * shape.x);
}

// The painted clouds as pictures (scripts/cloud_sprites.py: an atlas of 8 x 8 cells, each one cloud, R its tone from its
// shade to its lit white, A its alpha), as a painted sky has them: each a card standing on its layer `height` metres up,
// turned to the eye whole, so a cloud painted from the side stays one seen from the side, large near and small and crowded
// towards the horizon. One card at most in each cell of `spacing` metres of the layer (moving with the wind: `drift`), there
// by `amount` of the cover; on it a cloud put together of pieces, so no two are alike and none repeats in a row: a main one
// `size` metres across, give or take a third (on the near layer a tall or a wide heap, on the far a soft bank, a wide heap
// or a wisp) and up to three little ones round it, some behind it and some before, each its own size, place and mirror.
// Overhead, where a card would be seen edge on, the clouds give out from a height's sine of `thin.x` to `thin.y`. What a
// ray meets: x the tones laid far to near over one another, y how much they hide.
// cloud_sprites.py: begin
// cloud_sprites.py writes this: the atlas's cells by kind (tall heaps, wide low ones, little ones, far banks, wisps,
// thunderheads, grey rain clouds).
const int kSfeSpriteFirst[7] = int[](0, 6, 14, 34, 40, 48, 56);
const int kSfeSpriteCount[7] = int[](6, 8, 20, 6, 8, 8, 8);
// How much of its cell's width each cloud takes.
const float kSfeSpriteWidth[64] = float[](0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.182, 0.146, 0.193, 0.195, 0.416, 0.158, 0.213, 0.535, 0.172, 0.098, 0.223, 0.150, 0.164, 0.373, 0.201, 0.158, 0.227, 0.168, 0.143, 0.238, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.803, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.846, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875, 0.875);
// cloud_sprites.py: end
const int kSfeSpriteHits = 4;
// One piece of a card: the cloud `pick` of the atlas, `width` metres across, its base at `at` on the card (metres across and
// up from the card's foot; a wisp's middle there), mirrored by `flip`; what of it is at `uv` (metres on the card), and the
// pixel's level in the atlas's chain for `dist` metres off.
vec2 sfeSpritePiece(sampler2D sprites, vec2 uv, int pick, float width, vec2 at, bool flip, float dist, bool wisp) {
    float cell = width / max(kSfeSpriteWidth[pick], 0.05);
    vec2 local = (uv - at) / cell + vec2(0.5, wisp ? 0.5 : 0.12);
    if (local.x <= 0.0 || local.x >= 1.0 || local.y <= 0.0 || local.y >= 1.0) {
        return vec2(0.0);
    }
    if (flip) {
        local.x = 1.0 - local.x;
    }
    // A pixel spans about a thousandth of its distance: the texels of the cell it covers.
    // No coarser than the level a cloud's margin in its cell (scripts/cloud_sprites.py MARGIN, 32 texels: a texel of level 4
    // is 16, its filter's reach as many) still keeps it from its cell's edge: past that, it was cut off there in a straight line.
    float lod = min(log2(max(0.001 * dist / (cell / 512.0), 1.0)), 4.0);
    vec2 cellAt = vec2(float(pick % 8), float(pick / 8));
    vec4 texel = textureLod(sprites, (cellAt + vec2(local.x, 1.0 - local.y)) / 8.0, lod);
    // Its tone premultiplied by its alpha in the atlas, so its smaller levels blend it with only as much of the empty round
    // it as it covers.
    return vec2(texel.r / max(texel.a, 1e-3), texel.a);
}

// A piece (its tone and how much it covers) laid over what is laid so far, premultiplied (its tone times how much it
// covers, and how much): the same, premultiplied.
vec2 sfeSpriteOver(vec2 piece, vec2 under) {
    return vec2(piece.x * piece.y + under.x * (1.0 - piece.y), piece.y + under.y * (1.0 - piece.y));
}

int sfeSpritePick(int kind, float r) {
    return kSfeSpriteFirst[kind] + min(int(r * float(kSfeSpriteCount[kind])), kSfeSpriteCount[kind] - 1);
}

vec2 sfeSpriteLayer(sampler2D sprites, vec3 dir, float height, float size, float spacing, float amount, bool farLayer,
                    vec2 drift, vec2 thin, int salt, float overcast, float storm) {
    if (dir.y < 0.004 || amount <= 0.0) {
        return vec2(0.0);
    }
    vec2 h = normalize(dir.xz + vec2(1e-6, 0.0));
    float level = length(dir.xz);
    // How far off, along the ground, the ray crosses the layer, and how far off a card's foot may still be for its top
    // to reach up to the ray.
    // A card reaches about its biggest cloud's width each way and as high over its foot (the little ones by it, a third
    // bigger than its size at most).
    float reach = size * 1.5;
    float near = level * height / dir.y;
    // Past 60 km a cloud is a few pixels in the haze: none is looked for.
    if (near > 60000.0) {
        return vec2(0.0);
    }
    float far = min(min(near * (1.0 + reach / height), near + 12.0 * spacing), 60000.0);
    // No further than the cells looked through can hold, all round it: a box of them cut short on one side cut off every
    // card past it in a straight line across the sky.
    far = min(far, near + max(14.0 * spacing - 2.0 * reach - spacing, spacing));
    vec2 a = h * near + drift;
    vec2 b = h * far + drift;
    ivec2 lo = ivec2(floor((min(a, b) - reach) / spacing));
    ivec2 hi = ivec2(floor((max(a, b) + reach) / spacing));
    hi = min(hi, lo + ivec2(14));
    float dists[kSfeSpriteHits];
    vec2 hits[kSfeSpriteHits];
    int found = 0;
    for (int z = lo.y; z <= hi.y; ++z) {
        for (int x = lo.x; x <= hi.x; ++x) {
            ivec2 c = ivec2(x, z);
            // Only the cells along the ray, not its whole box: one whose middle is further from the stretch of the layer
            // under the ray than a card reaches cannot be met.
            vec2 middle = (vec2(c) + 0.5) * spacing;
            vec2 along = clamp(dot(middle - a, h), 0.0, far - near) * h + a;
            if (length(middle - along) > reach + spacing * 0.75) {
                continue;
            }
            uint k = sfeCellHash(c * 7 + ivec2(salt, salt * 31));
            float r0 = float(k & 0xffu) / 255.0;
            float r1 = float((k >> 8) & 0xffu) / 255.0;
            float r2 = float((k >> 16) & 0xffu) / 255.0;
            float r3 = float((k >> 24) & 0xffu) / 255.0;
            if (r0 > amount) {
                continue;
            }
            vec2 foot = (vec2(c) + 0.15 + 0.7 * vec2(r1, r2)) * spacing - drift;
            float dist = length(foot);
            if (dist < 1.0) {
                continue;
            }
            float width = size * (0.67 + 0.66 * r3);
            float up = (height + width * 0.3) / dist;
            float sine = up / sqrt(1.0 + up * up);
            if (r0 > amount * (1.0 - smoothstep(thin.x, max(thin.y, thin.x + 1e-3), sine))) {
                continue;
            }
            // The card turned to the eye whole, not only round: one high up, seen from under, would show its picture
            // drawn out up the sky.
            vec3 base = vec3(foot.x, height, foot.y);
            vec3 n = normalize(base + vec3(0.0, width * 0.3, 0.0));
            float towards = dot(dir, n);
            if (towards <= 1e-4) {
                continue;
            }
            float s = dot(base, n) / towards;
            vec3 right = normalize(cross(vec3(0.0, 1.0, 0.0), n));
            vec3 above = cross(n, right);
            vec3 at = dir * s - base;
            vec2 uv = vec2(dot(at, right), dot(at, above));
            if (abs(uv.x) > reach || uv.y < -width * 0.3 || uv.y > reach) {
                continue;
            }
            // The cloud: its main piece and up to three little ones round it, laid behind and before it.
            uint g = sfeCellHash(c * 13 + ivec2(salt * 7, 3));
            float g0 = float(g & 0xffu) / 255.0;
            int mainKind = farLayer ? (g0 < 0.55 ? 3 : (g0 < 0.8 ? 1 : 4)) : (g0 < 0.35 ? 0 : 1);
            // The weather's own clouds: thunderheads in a storm (grey rain clouds behind them), grey rain clouds on an
            // overcast day, as many as it is so; and no white little ones by them.
            float weather = float(sfeCellHash(c * 19 + ivec2(salt * 3, 11)) & 0xffffu) / 65535.0;
            bool dark = weather < max(storm, overcast);
            if (dark) {
                mainKind = weather < storm && !farLayer ? 5 : 6;
            }
            int mainPick = sfeSpritePick(mainKind, float((g >> 8) & 0xffu) / 256.0);
            int companions = dark ? 0 : 1 + int(((g >> 16) & 0xffu) % 3u);
            // Laid one over another premultiplied (x the tone times how much it covers, y how much): the tone of what is laid
            // so far mixed from nothing darkened every piece's edge, where it hardly covers, to the darkest shade, a dark
            // line drawn round every cloud.
            vec2 front = vec2(0.0);
            vec2 back = vec2(0.0);
            for (int j = 0; j < 3; ++j) {
                if (j >= companions) {
                    break;
                }
                uint q = sfeCellHash(c * 17 + ivec2(salt + 101 * (j + 1), j * 7 + 5));
                float q0 = float(q & 0xffu) / 255.0;
                float q1 = float((q >> 8) & 0xffu) / 255.0;
                float q2 = float((q >> 16) & 0xffu) / 255.0;
                int kind = farLayer && q2 < 0.5 ? 3 : 2;
                int pick = sfeSpritePick(kind, q1);
                float w = width * (kind == 2 ? 0.3 + 0.25 * q0 : 0.4 + 0.25 * q0);
                vec2 place = vec2((q0 - 0.5) * 1.5 * width, (q1 - 0.3) * 0.18 * width);
                vec2 piece = sfeSpritePiece(sprites, uv, pick, w, place, (q >> 24 & 1u) != 0u, s, false);
                if ((q >> 25 & 1u) != 0u) {
                    front = sfeSpriteOver(piece, front);
                } else {
                    back = sfeSpriteOver(piece, back);
                }
            }
            vec2 main = sfeSpritePiece(sprites, uv, mainPick, width, vec2(0.0), (g >> 24 & 1u) != 0u, s, mainKind == 4);
            vec2 hit = sfeSpriteOver(main, back);
            hit = vec2(front.x + hit.x * (1.0 - front.y), front.y + hit.y * (1.0 - front.y));
            if (hit.y < 0.02) {
                continue;
            }
            // Kept far to near, the nearest few.
            int i = found < kSfeSpriteHits ? found : kSfeSpriteHits - 1;
            if (found >= kSfeSpriteHits && s >= dists[i]) {
                continue;
            }
            while (i > 0 && dists[i - 1] > s) {
                dists[i] = dists[i - 1];
                hits[i] = hits[i - 1];
                --i;
            }
            dists[i] = s;
            hits[i] = hit;
            found = min(found + 1, kSfeSpriteHits);
        }
    }
    vec2 laid = vec2(0.0);
    for (int i = found - 1; i >= 0; --i) {
        laid = vec2(hits[i].x + laid.x * (1.0 - hits[i].y), hits[i].y + laid.y * (1.0 - hits[i].y));
    }
    // Its tone out of the premultiplied sum.
    return vec2(laid.x / max(laid.y, 1e-4), laid.y);
}

// The ceiling a deck of cloud closes into, seen from under (scripts/cloud_sprites.py deck: r its tone, g how early each
// texel is covered as the cover grows, 0.5 the painted masses' edge), a layer `height` metres up repeating over `tile`
// metres, going with the wind (`drift`): none of it at `cover` 0, the painting as it was drawn about halfway, whole at 1,
// its gaps closing from their edges in. What a ray meets: x the tone, y how much it hides.
vec2 sfeCloudDeck(sampler2D deckMap, vec3 dir, float height, float tile, vec2 drift, float cover) {
    if (dir.y < 0.01 || cover <= 0.0) {
        return vec2(0.0);
    }
    float t = height / dir.y;
    vec2 at = dir.xz * t + drift;
    // A pixel spans about a thousandth of its distance, drawn out along the layer the lower it is looked at.
    float lod = log2(max(0.001 * t / sqrt(dir.y) / (tile / 1024.0), 1.0));
    vec4 texel = textureLod(deckMap, at / tile, lod);
    float open = mix(1.0, -0.04, cover);
    // It comes in thin, a soft see-through veil its first patches, and grows thick and crisp edged as it closes.
    float soft = max(mix(0.1, 0.02, cover), 0.013 * exp2(lod));
    return vec2(texel.r, smoothstep(open - soft, open + soft, texel.g) * mix(0.4, 1.0, smoothstep(0.0, 0.6, cover)));
}

// The painted clouds drawn as the references draw them, in place of the heaps a ray marches through (those, seen from
// under, are round lumps -- their flat bases -- and their edges grainy with the steps): one layer at `look.z` metres seen
// in perspective, where a mass (the layer's red, blurred, drawn out `form.x` times along the wind) says there is cloud,
// and its outline is a union of round bumps -- a cumulus as it is drawn: arcs with clefts between them, not a smooth edge
// with noise on it, which only waves. The bumps stand on a grid in the layer, so up the sky, foreshortened, they stand
// close and stack the higher over the lower into domes; each is measured round on the sky (across as it is, up the sky by
// the height's sine) and flat under (`bump.x` as far below its middle as above); as big as `shape.y` metres across where
// the mass is, out to the mass's edge and `bump.y` past it, each `bump.z` bigger or smaller than the next; and smaller ones,
// `bump.w` of that, on the big ones' edge. Each bump is lit on its side up the sky near the cloud's edge (`look.x` of the
// way in), the cloud darker towards its bottom (`look.y`); `shape.w` how much tone is left between the painted bands.
float sfeShapeMass(sampler2D clouds, vec2 at, vec2 way, float stretch, float tile, float coverage, float lod, float shift) {
    vec2 q = vec2(dot(at, way) / stretch, dot(at, vec2(-way.y, way.x)));
    // Steep at its edge (three times the field's own slope), so the bumps there are whole or none; each layer from its own
    // part of the texture (`shift`).
    return (textureLod(clouds, q / tile + vec2(shift, shift * 0.61), lod).r - (1.0 - clamp(coverage, 0.0, 1.0))) * 3.0;
}

float sfeBumpHash(ivec2 cell, int salt) {
    return float(sfeCellHash(cell * 3 + ivec2(salt * 7919, salt * 104729)) & 0xffffu) / 65535.0;
}

// The union of the bumps of up to `size` metres round `at`: x how far inside the nearest-to-whole one it is (above 0
// inside), y how far up that bump it is (-1 its bottom, 1 its top). They stand on a grid of 1.4 sizes in the layer, so
// up the sky, foreshortened, they stand close and the higher stack over the lower into domes; each is measured round on
// the sky (across as it is, up the sky by the height's sine `fore`) and flat under (`bump.x` as far below its middle as
// above). `host` the big bumps' union here, for the small ones, or below -1 for the big ones themselves.
vec2 sfeBumps(sampler2D clouds, vec2 at, vec2 up, float fore, float size, int salt, float grow, float lift, vec4 bump, float host,
              vec2 way, float stretch, float tile, float coverage, float lod, float shift) {
    float cell = size * 1.4;
    ivec2 g = ivec2(floor(at / cell));
    vec2 side = vec2(-up.y, up.x);
    vec2 best = vec2(-9.0, 0.0);
    // A bump reaches 1/fore of its size up the layer: looked for as far as that, every way (the layer's grid is not turned
    // to the way up the sky), or one low over the horizon is cut off flat.
    int reach = clamp(int(ceil(1.0 / (1.4 * fore))) + 1, 2, 8);
    for (int z = -reach; z <= reach; ++z) {
        for (int x = -reach; x <= reach; ++x) {
            ivec2 c = g + ivec2(x, z);
            vec2 middle = (vec2(c) + 0.15 + 0.7 * vec2(sfeBumpHash(c, salt), sfeBumpHash(c, salt + 1))) * cell;
            float m = sfeShapeMass(clouds, middle, way, stretch, tile, coverage, lod, shift) + lift;
            if (host > -1.0) {
                m = min(m, 1.0) * (1.0 - smoothstep(0.25, 0.6, host));
            }
            float r = clamp(m * grow, 0.0, 1.0) * size * (1.0 - bump.z + 2.0 * bump.z * sfeBumpHash(c, salt + 2));
            if (r <= 1.0) {
                continue;
            }
            vec2 off = at - middle;
            float upward = dot(off, up) * fore;
            upward = upward < 0.0 ? upward / max(bump.x, 0.05) : upward;
            float inside = 1.0 - length(vec2(dot(off, side), upward)) / r;
            if (inside > best.x) {
                best = vec2(inside, upward / r);
            }
        }
    }
    return best;
}

// One layer of them at `height`, from its own part of the texture (`shift`), `far` 0 the nearest and 1 the farthest:
// the far ones' edges softer (`layered.y` pixels against the near ones' `layered.x`), and thin towards their edge a little
// of the sky shows through (`layered.z`).
vec4 sfeCloudShapes(sampler2D clouds, vec3 dir, float coverage, vec2 drift, vec3 lit, vec3 shade, vec3 lightColour, vec3 toLight,
                    vec4 shape, vec4 outline, vec4 heap, vec4 form, vec4 look, vec4 bump, float height, float shift, float far, vec4 layered) {
    float t = height / max(dir.y, 0.015);
    vec2 at = dir.xz * t + drift;
    vec2 way = dot(drift, drift) > 1.0 ? normalize(-drift) : vec2(0.8, 0.6);
    float stretch = max(form.x, 0.2);
    // The mass blurred alike near and far: blurred more far off it ran into great smooth blobs.
    const float lod = 1.5;
    // Up the sky, in the layer: towards the point over the eye.
    vec2 up = -normalize(dir.xz + vec2(1e-5, 0.0));
    float fore = max(dir.y, 0.05);
    float big = max(shape.y, 50.0);
    int salt = 11 + int(shift * 1000.0);
    vec2 b1 = sfeBumps(clouds, at, up, fore, big, salt, 20.0, bump.y, bump, -9.0, way, stretch, heap.z, coverage, lod, shift);
    vec2 b2 = sfeBumps(clouds, at, up, fore, big * bump.w, salt + 18, 30.0, 0.0, bump, b1.x, way, stretch, heap.z, coverage, lod, shift);
    bool small = b2.x > b1.x;
    float inside = max(b1.x, b2.x);
    float upness = small ? b2.y : b1.y;
    // A crisp edge near, soft far: pixels (a thousandth of the distance each) over the bump's size.
    float soft = clamp(t * 0.001 * mix(layered.x, layered.y, far) / (small ? big * bump.w : big), 0.01, 0.6);
    float body = smoothstep(0.0, soft, inside);
    body *= 1.0 - layered.z + layered.z * smoothstep(0.0, 0.35, inside);
    // Each bump lit on its side up the sky, but only near the cloud's edge (`look.x` of the way in): inside, where one bump
    // lies deep in another, the cloud's own tone, so the bumps inside do not show as scales; darker towards the bottom.
    float edge = 1.0 - smoothstep(0.0, max(look.x, 0.01), inside);
    float tone = 0.62 + edge * 0.38 * clamp(upness * 1.6, -1.0, 1.0) + 0.15 * smoothstep(0.1, 0.6, inside);
    float below = sfeShapeMass(clouds, at - up * big * 2.0, way, stretch, heap.z, coverage, lod, shift);
    tone = clamp(tone - (1.0 - smoothstep(-0.1, 0.2, below)) * look.y, 0.0, 1.0);
    float bands = mix(smoothstep(0.3, 0.45, tone) * 0.5 + smoothstep(0.62, 0.78, tone) * 0.5, tone, shape.w);
    // A painted cloud's shade is lighter than the sky round it, a blue between the sky and its lit white.
    vec3 under = mix(shade, lit, 0.45);
    vec3 colour = mix(under, lit, bands);
    // The light through the thin of a cloud near the sun.
    float towards = pow(max(dot(dir, toLight), 0.0), 6.0);
    colour += lightColour * 0.25 * towards * (1.0 - smoothstep(0.0, 0.15, inside));
    // Wisps: the mass drawn out further along the wind, faint, only where the body is not.
    float fw = sfeShapeMass(clouds, at, way, stretch * max(form.z, 0.2), heap.z, coverage, lod, shift + 0.19);
    float wisp = smoothstep(-0.15, 0.0, fw) * form.y * (1.0 - body);
    float alpha = body + wisp;
    vec3 wispColour = mix(lit, under, 0.35);
    return vec4((colour * body + wispColour * wisp) / max(alpha, 1e-4), alpha);
}

// The heaped clouds along `dir`, seen from the ground: rgb the colour of what the ray met, a how much of what is behind it hides.
// `shape`, `outline` and `heap` the Painted sky's paint[7], [8] and [9].
vec4 sfePuffs(sampler2D clouds, vec3 dir, vec3 toLight, float coverage, vec2 drift, vec3 lit, vec3 shade, vec3 lightColour, float skyGrey,
              vec4 shape, vec4 outline, vec4 heap) {
    float enter = kSfePuffBase / dir.y;
    float leave = min((kSfePuffBase + heap.w) / dir.y, enter + kSfePuffPath);
    float ds = (leave - enter) / float(SFE_CLOUD_STEPS);
    // A step's place shaken from pixel to pixel: the bands the even steps would draw become a fine grain the frames smooth.
    // By the direction, not the pixel: vertex shaders include this file too (water.vs, particle_sprite.vs), and they have
    // no pixel to go by.
    // A new one every frame (the drift moves every frame), so the frames' smoothing averages it away rather than leaving a
    // still grain.
    float shake = sfeHash12(dir.xz * 3971.0 + vec2(dir.y * 2713.0, dir.y * 911.0) + fract(drift * 0.731) * 97.0);
    float towards = pow(max(dot(dir, toLight), 0.0), 4.0);
    float tones = 0.0;
    float thins = 0.0;
    float through = 1.0;
    for (int i = 0; i < SFE_CLOUD_STEPS; ++i) {
        float t = enter + (float(i) + shake) * ds;
        vec3 p = dir * t;
        float bulge; float unused; float d = sfePuffAt(clouds, p, coverage, drift, t, 1.0, shape, heap, bulge);
        if (d <= 0.002) {
            continue;
        }
        // What lies towards the light, two steps of it.
        float towardsLight = sfePuffAt(clouds, p + toLight * 140.0, coverage, drift, t, 0.0, shape, heap, unused) * 280.0
            + sfePuffAt(clouds, p + toLight * 480.0, coverage, drift, t, 0.0, shape, heap, unused) * 520.0;
        float reached = exp(-(towardsLight + d * 90.0) * kSfePuffShade);
        float h = clamp((p.y - kSfePuffBase) / heap.w, 0.0, 1.0);
        // Cotton: bright where the light gets to it, the undersides the sky's own colour, never black.
        float tone = smoothstep(0.05, 0.85, reached * mix(0.62, 1.0, smoothstep(0.0, 0.6, h)) + (bulge - 0.52) * 1.5);
        float a = 1.0 - exp(-d * kSfePuffThick * ds);
        tones += through * a * tone;
        thins += through * a * (1.0 - d);
        through *= 1.0 - a;
        if (through < 0.02) {
            break;
        }
    }
    float hides = 1.0 - through;
    if (hides <= 0.001) {
        return vec4(0.0);
    }
    // Painted: flat bands of tone with a soft step between them and some of the volume left in them, under a clean outline.
    float tone = tones / hides;
    float bands = mix(smoothstep(0.34, 0.42, tone) * 0.55 + smoothstep(0.66, 0.74, tone) * 0.45, tone, shape.w);
    // The thin of a cloud towards the sun has light coming through it.
    vec3 colour = mix(shade, lit, bands) + (lightColour * 0.3 + vec3(skyGrey) * 0.7) * towards * (thins / hides) * 0.8;
    return vec4(colour, smoothstep(outline.x, max(outline.y, outline.x + 1e-3), hides));
}

// A flat thin layer of cloud high above the heaps, from the layer's texture stretched along `way`: how much of the sky it veils.
float sfeCloudVeil(sampler2D clouds, vec3 dir, float height, vec2 way, float stretch, float tile, vec2 drift, float from, float to) {
    vec2 at = dir.xz * (height / dir.y) + drift;
    vec2 q = vec2(dot(at, way) / stretch, dot(at, vec2(-way.y, way.x)));
    vec3 c = textureLod(clouds, q / tile, 2.5).rgb;
    return smoothstep(from, to, c.r * 0.85 + c.g * 0.15);
}

// The sky painted, for the cartoon look: two colours and a clean sweep between them where the real one scatters, a
// sun and a moon drawn large enough to read, and clouds in layers, soft heaps a ray goes through (sfePuffs) under thin veils.
vec3 sfeCartoonSky(sampler2D skyLut, sampler2D clouds, sampler2D sprites, sampler2D deckMap, vec3 dir, vec3 toSun, vec3 sunColor, float brightness, float coverage, vec2 drift, float seconds, bool withSunDisk, vec4 paint[23]) {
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
    float deck = smoothstep(paint[10].x, max(paint[10].y, paint[10].x + 1e-3), coverage);
    float behind = deck * paint[22].y;
    vec3 deckGrey = vec3(dot(mix(zenith, horizon, 0.55), vec3(0.2126, 0.7152, 0.0722))) * vec3(0.93, 0.95, 1.0)
        * mix(paint[10].z, paint[10].z * paint[10].w, smoothstep(paint[10].y, 1.0, coverage));
    zenith = mix(zenith, deckGrey * 0.92, behind);
    horizon = mix(horizon, deckGrey * 1.08, deck);
    vec3 sky = mix(horizon, zenith, pow(smoothstep(-0.02, paint[5].w, dir.y), 0.8));
    if (behind > 0.0 && dir.y > 0.0) {
        // Not flat: broad soft areas of it a little lighter or darker, as a painted overcast is, drifting with the wind.
        vec2 over = dir.xz * (2600.0 / max(dir.y, 0.05)) + drift * 0.6;
        float lump = textureLod(clouds, over / 26000.0, 4.0).r;
        sky *= mix(1.0, mix(1.0 - paint[11].w, 1.0 + paint[11].w * 0.8, smoothstep(0.25, 0.75, lump)), behind * smoothstep(0.0, 0.25, dir.y));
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
        sky += sfeStars(dir, toSun, seconds, paint[12]) * night * paint[4].w * seen;
        // Now and then a shooting star, and seldom a comet with a long glowing tail.
        sky += (sfeStreak(dir, seconds, paint[13].x / 60.0, radians(paint[13].y), 0.8, 0.6, 0.0012, 2.5, vec3(1.0, 0.97, 0.9), 17)
            + sfeStreak(dir, seconds, paint[13].z / 3600.0, radians(paint[13].w), 6.0, 0.7, 0.004, 3.0, vec3(0.82, 1.0, 0.95), 91))
            * night * step(0.0, dir.y) * min(paint[4].w * 10.0, 1.0) * seen;
        if (withSunDisk) {
            float cosMoon = dot(dir, -toSun);
            float disk = smoothstep(0.9989, 0.99915, cosMoon);
            float halo = pow(max(cosMoon, 0.0), 90.0) * 0.35 + pow(max(cosMoon, 0.0), 12.0) * 0.06;
            sky += vec3(1.0, 0.96, 0.82) * (disk * 1.6 * seen + halo * brightness * 0.05) * night * step(0.0, dir.y + 0.02);
        }
    }

    if (dir.y > 0.01 && coverage > 0.001) {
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
        vec3 deckShade = coverGrey * paint[21].x * mix(vec3(1.0), vec3(0.84, 0.93, 1.16), paint[21].z);
        lit = mix(lit, vec3(coverGrey * paint[21].y), deck);
        shade = mix(shade, deckShade, deck);
        under = mix(under, deckShade, deck);
        // Layers, far to near, each at its own height and going its own way: wisps of ice high up, a thin sheet below them, and
        // the heaps. Their going past one another is what shows there is depth up there.
        float veils = mix(0.45, 0.8, clamp(coverage, 0.0, 1.0)) * paint[5].z;
        float edge = paint[8].z;
        float soft = paint[8].w;
        float high = sfeCloudVeil(clouds, dir, 7200.0, vec2(0.8, 0.6), 4.0 * paint[11].z, 9000.0, drift * 0.55, edge, edge + soft) * veils * 0.45;
        sky = mix(sky, mix(lit, vec3(skyGrey) * 1.6, paint[9].x), high * smoothstep(0.02, 0.2, dir.y));
        float middle = sfeCloudVeil(clouds, dir, 3600.0, vec2(0.97, -0.24), 1.7 * paint[11].z, 16000.0, vec2(drift.y, -drift.x) * 0.3 + drift * 0.45, edge + 0.02, edge + 0.02 + soft * 0.93) * veils * 0.4;
        sky = mix(sky, mix(shade, lit, paint[9].y), middle * smoothstep(0.02, 0.16, dir.y));
        // A painter's heaps stand along the horizon, seen from the side; overhead, where the real ones would show only their
        // flat bases, they grow fewer and smaller up the sky (not fainter: a faded heap is a ghost of one) and the sky is
        // left to the veils -- except under a deck, which takes them all in.
        float fewer = smoothstep(paint[11].x, max(paint[11].y, paint[11].x + 1e-3), dir.y);
        float heaped = mix(coverage * (1.0 - fewer), coverage, deck);
        // Far off they thin into the haze along the horizon, and are gone before they come to it.
        // Under a deck none is gone: the horizon is all cloud and haze, and what is behind it (the sun or the moon low
        // down) must not show through.
        float far = mix(smoothstep(0.012, 0.11, dir.y), 1.0, deck);
        if (paint[19].x > 0.5) {
            // Painted pictures, in two layers: the far one higher, fewer, bigger, fainter and bluer, laid under the near.
            vec2 thin = vec2(paint[11].x, paint[11].y);
            // The near one first: where it hides the sky whole the far one behind it is not looked for.
            vec2 layer[2];
            // Closing into the deck they grow.
            float grow = mix(1.0, paint[22].x, deck);
            // And the deck's ceiling over the near ones, under the far: what closes the sky overhead, where the pictures,
            // seen from the side, do not reach.
            vec2 ceiling = sfeCloudDeck(deckMap, dir, paint[22].z, paint[22].w, drift * 0.8, deck);
            for (int i = 0; i < 2; ++i) {
                float amount = clamp(heaped * 2.0, 0.0, 1.0) * paint[19].w * (i == 1 ? paint[20].w : 1.0);
                layer[i] = i == 1 && 1.0 - (1.0 - layer[0].y) * (1.0 - ceiling.y) > 0.98 ? vec2(0.0)
                    : sfeSpriteLayer(sprites, dir, i == 1 ? paint[20].y : paint[20].x, paint[19].y * grow * (i == 1 ? paint[20].z : 1.0),
                                     paint[19].z * (i == 1 ? paint[20].z : 1.0), amount, i == 1, drift * (i == 1 ? 0.6 : 1.0), thin, 41 + i * 17,
                                     deck, paint[21].w);
            }
            for (int i = 1; i >= 0; --i) {
                // The ceiling between the far ones and the near.
                if (i == 0 && ceiling.y > 0.0) {
                    vec3 d = mix(under, lit, ceiling.x);
                    sky = mix(sky, mix(mix(horizon, d, 0.45), d, smoothstep(0.04, 0.3, dir.y)), ceiling.y * far);
                }
                vec2 laid = layer[i];
                if (laid.y <= 0.0) {
                    continue;
                }
                float k = float(i);
                vec3 c = mix(under, lit, laid.x);
                c = mix(c, sky, paint[17].w * k);
                float alpha = laid.y * (1.0 - (1.0 - paint[17].z) * k);
                vec3 cloud = mix(mix(horizon, c, 0.45), c, smoothstep(0.04, 0.3, dir.y));
                sky = mix(sky, cloud, alpha * far);
            }
        } else if (paint[15].w > 0.5) {
            // Drawn, in layers as the references are: each further one higher, from its own part of the texture, fewer,
            // fainter, bluer and softer at the edge; laid far to near, the near over the far.
            int layers = int(clamp(paint[17].x, 1.0, 3.0) + 0.5);
            for (int i = layers - 1; i >= 0; --i) {
                float k = layers > 1 ? float(i) / float(layers - 1) : 0.0;
                vec4 c = sfeCloudShapes(clouds, dir, heaped * (1.0 - paint[18].w * float(i)), drift, lit, shade, lightColour, toLight,
                                        paint[7], paint[8], paint[9], paint[14], paint[15], paint[16],
                                        paint[15].z * pow(max(paint[17].y, 1.0), float(i)), 0.37 * float(i), k, paint[18]);
                c.rgb = mix(c.rgb, sky, paint[17].w * k);
                c.a *= 1.0 - (1.0 - paint[17].z) * k;
                vec3 cloud = mix(mix(horizon, c.rgb, 0.45), c.rgb, smoothstep(0.04, 0.3, dir.y));
                sky = mix(sky, cloud, c.a * far);
            }
        } else {
            vec4 puffs = sfePuffs(clouds, dir, toLight, heaped, drift, lit, shade, lightColour, skyGrey, paint[7], paint[8], paint[9]);
            vec3 cloud = mix(mix(horizon, puffs.rgb, 0.45), puffs.rgb, smoothstep(0.04, 0.3, dir.y));
            sky = mix(sky, cloud, puffs.a * far);
        }
    }
    return sky;
}

// Everything above the ground along dir: the atmosphere, the clouds in front of it and, when asked, the sun disk.
vec3 sfeSky(sampler2D skyLut, sampler2D clouds, sampler2D sprites, sampler2D deckMap, vec3 dir, vec3 toSun, vec3 sunColor, float brightness, float coverage, vec2 drift, float seconds, bool withSunDisk, float cartoon, vec4 paint[23]) {
    // The painted sky instead, past halfway: the two are too different to blend into anything but mud.
    if (cartoon > 0.5) {
        return sfeCartoonSky(skyLut, clouds, sprites, deckMap, dir, toSun, sunColor, brightness, coverage, drift, seconds, withSunDisk, paint);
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

    if (dir.y > 0.01 && coverage > 0.001) {
        // The ray meets the bottom of the layer here; where the cloud is piled high it meets its dome earlier, so the
        // point is read again at that height. That one step is what makes a cloud a body standing in the sky rather
        // than a pattern painted on it: the near side of a heap hides its far side, and its edge bulges.
        // Walked up the dome of the cloud rather than straight to the flat layer: the step raises the point to the
        // height the cloud reaches there and reads it again, so a heap hides its own far side and its edge bulges.
        // The walk and the slopes read the coarse lumps only; the fine ones are for the silhouette, once, at the end.
        if (!withSunDisk) {
            // A reflection reads the sky for every ray that leaves the screen, and what it shows is a broken,
            // shifting patch of it: the dome walk and its slopes would be paid for a hundred times over for
            // something no eye can follow. The flat layer, lit by how thick it is, is enough there.
            float sheet = sfeCloudField(clouds, dir.xz * (kSfeCloudHeight / dir.y), coverage, drift, 0.0);
            float density = smoothstep(0.0, 0.17, sheet);
            if (density > 0.001) {
                float high = sfeCloudTop(sheet) / kSfeCloudThickness;
                vec3 ambient = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0)) * brightness;
                vec3 cloud = ambient * (1.15 + 0.85 * high) + sunColor * (1.4 * high * high + 0.12);
                sky = mix(sky, cloud, density * smoothstep(0.015, 0.22, dir.y) * 0.94);
            }
            return sky;
        }
        float detail = smoothstep(0.08, 0.32, dir.y);
        vec2 base = dir.xz * (kSfeCloudHeight / dir.y);
        vec2 xz = base;
        float coarse = sfeCloudField(clouds, xz, coverage, drift, 0.0);
        if (coarse > -0.25) {
            // Along the ray to the height the cloud reaches here -- but not far: seen at a low angle that step runs
            // kilometres sideways, and the cloud smears into ribbons instead of standing up.
            vec2 shift = dir.xz * (sfeCloudTop(coarse) * 0.32 / dir.y);
            float reach = length(shift);
            if (reach > 260.0) {
                shift *= 260.0 / reach;
            }
            xz = base + shift;
            coarse = sfeCloudField(clouds, xz, coverage, drift, 0.0);
        }
        float field = sfeCloudField(clouds, xz, coverage, drift, detail);
        float density = smoothstep(0.0, 0.17, field);
        if (density > 0.001) {
            // The dome's own slope, from how the height changes a step either way: the light falls on it as on any
            // surface, so one side of every heap is lit and the other is not.
            const float kStep = 120.0;
            float here = sfeCloudTop(coarse);
            float slopeX = (sfeCloudTop(sfeCloudField(clouds, xz + vec2(kStep, 0.0), coverage, drift, 0.0)) - here) / kStep;
            float slopeZ = (sfeCloudTop(sfeCloudField(clouds, xz + vec2(0.0, kStep), coverage, drift, 0.0)) - here) / kStep;
            vec3 N = normalize(vec3(-slopeX, 1.0, -slopeZ));
            // Wrapped: a cloud is lit through as much as on, so the turn from light to shade is a long one.
            float lambert = clamp((dot(N, toSun) + 0.35) / 1.35, 0.0, 1.0);
            // The shade of the clouds up-sun of this one, which is what makes a bank of them dark underneath.
            vec2 towardSun = normalize(toSun.xz + vec2(1e-4));
            float far = sfeCloudDensity(clouds, xz + towardSun * 2200.0, coverage, drift, 0.0);
            float deep = exp(-far * 1.6);
            float mu = dot(dir, toSun);
            // The rim of a cloud with the sun behind it: thin there, so the light comes through.
            float silver = pow(max(mu, 0.0), 8.0) * (1.0 - density * 0.85) * 2.2;
            vec3 ambient = sfeSkyRadiance(skyLut, vec3(0.0, 1.0, 0.0)) * brightness;
            // How high this part of the cloud stands: the tops are in the sun and white, the flanks and the base grey.
            float high = sfeCloudTop(max(field, coarse)) / kSfeCloudThickness;
            float light = mix(high, lambert, 0.5);
            vec3 cloud = ambient * (1.15 + 0.5 * high + 0.35 * lambert) + sunColor * (2.4 * light * light * deep + 0.5 * silver + 0.12 * deep);
            // Thin towards the horizon, where the layer is seen edge on through a lot of haze.
            float fade = smoothstep(0.015, 0.22, dir.y);
            sky = mix(sky, cloud, density * fade * 0.94);
        }
    }
    return sky;
}

#endif
