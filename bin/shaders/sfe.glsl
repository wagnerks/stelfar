#ifndef SFE_GLSL
#define SFE_GLSL

// SFE_VERTEX_ID is the vertex's number in the shared vertex buffer: an indexed draw's index plus its base vertex (the
// mesh's place in that buffer). SFE_MESH_VERTEX_ID is its number in its own mesh, the same wherever the mesh was
// uploaded; it holds for indexed draws (a draw without indices has no base vertex on OpenGL).
#ifdef VULKAN
#extension GL_ARB_shader_draw_parameters : require
#define SFE_SET(setIdx, bindingIdx) set = setIdx, binding = bindingIdx
#define SFE_PUSH_BLOCK layout(push_constant) uniform
#define SFE_INSTANCE_ID gl_InstanceIndex
#define SFE_VERTEX_ID gl_VertexIndex
#define SFE_MESH_VERTEX_ID (gl_VertexIndex - gl_BaseVertexARB)
#else
#extension GL_ARB_shader_draw_parameters : require
// OpenGL's program finds each descriptor by its name and the pipeline gives it its unit by its set and binding, as every
// backend reads them (OpenGLRHI::bindUnits): what the text says here is only a place holder, the same for all.
#define SFE_SET(setIdx, bindingIdx) binding = 0
#define SFE_PUSH_BLOCK layout(std140) uniform
// gl_InstanceID starts at 0 whatever firstInstance is; gl_InstanceIndex on Vulkan includes it.
#define SFE_INSTANCE_ID (gl_InstanceID + gl_BaseInstanceARB)
#define SFE_VERTEX_ID gl_VertexID
#define SFE_MESH_VERTEX_ID (gl_VertexID - gl_BaseVertexARB)
#endif

// sfeShadowAt(map, at): an array shadow map (`at`: uv, layer, depth) read at its top level by no derivatives, so in a loop
// and in a branch too: by the level itself, which costs a card a fraction of what gradients, though none, do.
#if defined(VULKAN) || defined(GL_EXT_texture_shadow_lod)
#extension GL_EXT_texture_shadow_lod : enable
#define sfeShadowAt(map, at) textureLod(map, at, 0.0)
#else
#define sfeShadowAt(map, at) textureGrad(map, at, vec2(0.0), vec2(0.0))
#endif

// A hash that gives the same bits on every compiler path: integer arithmetic only. The usual
// fract(sin(x) * 43758.5453) does not -- sin() of a large argument differs in its low bits between the
// OpenGL driver's GLSL compiler and the SPIR-V path, and the multiply turns that into another value.
// Quantises p to 1/256 before hashing; mark the expression that builds p `precise` at the call site.
float sfeHash12(vec2 p) {
    uvec2 v = uvec2(ivec2(floor(p * 256.0)));
    v = v * 1664525u + 1013904223u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    v.x += v.y * 1664525u;
    v.y += v.x * 1664525u;
    v ^= v >> 16u;
    return float(v.x >> 8u) / 16777216.0;
}

// A hole a thin sheet lets the sun through in the sun's shadow map (a leaf card): wherever the 2 cm cell across the light
// (`across`, metres) draws under `share`. The same cell for every sheet along a ray, so the share holds however many of
// them deep a crown is (each leaf holed by itself let the share to the power of the leaves through); fixed in the world,
// so it does not crawl as the view moves the cascades. Bit 16 of the map mask: a thin sheet (MaterialComponent::thin).
bool sfeLightHole(float mapMask, vec2 across, float share) {
    return (uint(mapMask + 0.5) & 16u) != 0u && sfeHash12(floor(across / 0.02)) < share;
}

// 0..1 for a vertex of a model standing at `origin`, passed on flat so each triangle takes its first (or, on OpenGL,
// last) vertex's: the point at which that triangle of a cut-out surface, a leaf, dissolves (SfeMaterial::dissolve).
// Where the model stands tells two trees of one model apart, so they do not lose the same leaves. `vertex` is the
// vertex's number in its own mesh (SFE_MESH_VERTEX_ID), so which leaves go does not hang on what was uploaded before it.
float sfePieceKey(uint vertex, vec3 origin) {
    uvec3 v = uvec3(vertex, uvec2(ivec2(floor(origin.xz * 4.0))));
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    return float(v.y >> 8u) / 16777216.0;
}

// Jimenez's interleaved gradient noise, fract(52.9829189 * fract(dot(p + 5.588238 * frame, vec2(0.06711056,
// 0.00583715)))), in fixed point. The float form came out different on OpenGL and Vulkan for the same pixel --
// the two shader compilers evaluate it differently even marked precise -- so everything it rotates differed
// between backends. Integer arithmetic has one result: the inner fract keeps 16 bits (the frame shift adds
// frame * 5.588238 * (0.06711056 + 0.00583715) = frame * 26716 / 2^16), and the outer multiply wraps modulo
// 2^32, which is exactly the outer fract.
float sfeInterleavedGradientNoise(vec2 p, uint frame) {
    uvec2 pixel = uvec2(p);
    uint inner = (pixel.x * 4398u + pixel.y * 383u + frame * 26716u) & 0xFFFFu; // fract(dot(p, k)) * 2^16
    uint outer = inner * 3472289u;                                              // fract(52.9829189 * inner / 2^16) * 2^32
    return float(outer >> 8u) / 16777216.0;
}

// The noise a dither drops a pixel by where the temporal resolve puts the frames together: the interleaved gradient noise
// turned each frame by the resolve's jitter, whose x is a Halton sequence even over its phases (RenderSystem), so over
// the resolve's frames a pixel is dropped as often as its share asks and the resolve gives the share back, as it does
// a triangle's edge. A pattern that stands still drops the same pixels in every frame: dots the resolve keeps, a far
// wood's crowns a checkered grain. `jitter` is the jitter in pixels (SFE_JITTER); with none it stands still.
float sfeResolvedNoise(vec2 fragCoord, vec2 jitter) {
    return fract(sfeInterleavedGradientNoise(fragCoord, 0u) + jitter.x + 0.5);
}

// A pattern that stands still and still leaves no grain: each texel of a 4x4 block takes its own sixteenth, in an order
// that spreads neighbours apart (Bayer), and a blur over exactly one block (block_blur.cs) puts the sixteen back
// together. x the sixteenth itself, (index + 0.5) / 16; y the golden ratio's sequence over the same, in another order.
vec2 sfeBlockNoise(vec2 fragCoord) {
    const float BAYER[16] = float[16](0.0, 8.0, 2.0, 10.0, 12.0, 4.0, 14.0, 6.0, 3.0, 11.0, 1.0, 9.0, 15.0, 7.0, 13.0, 5.0);
    ivec2 cell = ivec2(fragCoord) & 3;
    float index = BAYER[cell.y * 4 + cell.x];
    return vec2((index + 0.5) / 16.0, fract(0.5 + index * 0.618034));
}

// What is right at the camera fades out towards the near plane rather than being cut off by it: over the first
// SFE_NEAR_FADE of the near distance past it, more of its pixels dropped in a dither the nearer it is. Measured off
// the depth buffer's own value: with the far plane far off, a depth z is near / (1 - z) away, so (distance - near) /
// near is z / (1 - z) -- whatever the near plane is, and with no matrices. Every surface drawn into the view asks it
// first thing, but the ground (g_buffer_terrain.fs). Never under SFE_NO_NEAR_FADE: the variant GpuScene draws what is
// nowhere near the camera by (GpuScene::fragmentVariant), its discard gone, so a shader with no other keeps the early
// depth test -- the fade's discard alone cost a wood's surfaces at 4K a quarter of their time, for the few things that
// ever come within a hand of the eye.
const float SFE_NEAR_FADE = 0.2;
bool sfeNearFaded(vec4 fragCoord) {
#ifdef SFE_NO_NEAR_FADE
    return false;
#else
    float past = (1.0 - fragCoord.z) / max(fragCoord.z, 1e-6);
    return past < SFE_NEAR_FADE * sfeInterleavedGradientNoise(fragCoord.xy, 0u);
#endif
}

// vec2(cos(a), sin(a)) without the built-ins, which differ in their low bits between the OpenGL driver's
// GLSL compiler and the SPIR-V path. a is folded to [-pi/4, pi/4] around the nearest quarter turn, where
// Taylor series to the 9th power are within 3e-8, far below a pixel for any disc radius in use.
vec2 sfeCosSin(float a) {
    const float halfPi = 1.5707963267948966;
    precise float q = floor(a / halfPi + 0.5);
    precise float r = a - q * halfPi;
    precise float r2 = r * r;
    precise float s = r * (1.0 - r2 / 6.0 * (1.0 - r2 / 20.0 * (1.0 - r2 / 42.0 * (1.0 - r2 / 72.0))));
    precise float c = 1.0 - r2 / 2.0 * (1.0 - r2 / 12.0 * (1.0 - r2 / 30.0 * (1.0 - r2 / 56.0)));
    int quadrant = int(q) & 3;
    if (quadrant == 1) {
        return vec2(-s, c);
    }
    if (quadrant == 2) {
        return vec2(-c, -s);
    }
    if (quadrant == 3) {
        return vec2(s, -c);
    }
    return vec2(c, s);
}

// The G-buffer's first target, RGBA8: x metallic, y specular factor, z the shading model and a share it takes, w a second
// number the model takes. z holds the model in its top three bits and the share, in 31 steps of 0..1, in its lower five
// (sfeGBufferMaterial; sfeShading, sfeCoat read them back). The lighting, the AO, the contact shadow and the particles
// each go by the model, and what each does with it is told where it is read.
// - kSfeShadeLit: the usual. The share is its clearcoat; w the coat's roughness, or, with no coat, how much sunlight it
//   lets through (sfeThrough): a body of needles.
const uint kSfeShadeLit = 0u;
// - kSfeShadeThin: a thin sheet that light comes through (MaterialComponent::thin): a leaf, a blade of grass, paper. w how
//   much of the sun it lets through (sfeThrough); thin to the ambient occlusion (ssao.cs, thinFloor), to the contact
//   shadow (sun_shadow.fs) and to the particles, which pass it.
const uint kSfeShadeThin = 1u;
// - kSfeShadeGlint: shaded as it is, and where it mirrors the sun into the eye it flashes, blinding (a bald crown). The
//   share is how much of that flash: where a surface's shine ends it dies away rather than stops at a line.
const uint kSfeShadeGlint = 2u;
// - kSfeShadeGround: shaded as it is, and told apart as the ground by the lighting, the particles and an application's
//   hooks (SfeLitSurface::ground).
const uint kSfeShadeGround = 3u;
// - kSfeShadeFur: fur (SFE::Fur), its strands and the skin among them, shaded as they are. Thin as a sheet: its strands
//   one in front of another neither shut the sky's light out of each other in the ambient occlusion (ssao.cs: no darker
//   than a thin sheet, thinFloor) nor cast the contact shadow (sun_shadow.fs). Its own shade down among its strands is its
//   own (sfe_gbuffer_surface.glsl, SFE_GBUFFER_FUR): a fur's shells, each a pixel deeper than the last, stood to the
//   ambient occlusion as a deep, close-packed grille, and a wolf's coat went dark brown.
const uint kSfeShadeFur = 4u;
// - kSfeShadeHair: a strand or a lock of hair. It mirrors light as a strand does, in a band across the hair (sfeHairSheen,
//   sfe_pbr.glsl) rather than a spot: its share is how strong the sheen is, w which way the hair goes (sfeHairWayPacked).
//   Its own shade among the rest is its own, as fur's is: thin as fur to the ambient occlusion and the contact shadow.
const uint kSfeShadeHair = 5u;
// - kSfeShadeEye: an eye, a wet ball in its socket. Its share is its clearcoat and w the coat's roughness, as the usual
//   surface's. The spots of light a drawn eye has are the application's (sfeUserMirrorsSun, ...Sky and ...Lamp, sfe_user_lighting.glsl);
//   the picture is not searched for what it mirrors (ssr.fs): that finds the lids.
const uint kSfeShadeEye = 6u;
vec4 sfeGBufferMaterial(float metallic, float specFactor, uint shading, float share, float second) {
    const float packed = float((shading << 5u) | uint(round(clamp(share, 0.0, 1.0) * 31.0))) / 255.0;
    return vec4(clamp(metallic, 0.0, 1.0), clamp(specFactor, 0.0, 1.0), packed, clamp(second, 0.0, 1.0));
}
uint sfeShading(vec4 material) {
    return uint(round(material.z * 255.0)) >> 5u;
}
// The share sfeGBufferMaterial was given, whatever it is to its model.
float sfeCoat(vec4 material) {
    return float(uint(round(material.z * 255.0)) & 31u) / 31.0;
}
// The clear coat a surface has: the usual one's or an eye's.
float sfeClearcoat(vec4 material) {
    const uint shading = sfeShading(material);
    return shading == kSfeShadeLit || shading == kSfeShadeEye ? sfeCoat(material) : 0.0;
}
// Whether a surface of this model has a share to write.
bool sfeTakesShare(uint shading) {
    return shading == kSfeShadeLit || shading == kSfeShadeHair || shading == kSfeShadeGlint || shading == kSfeShadeEye;
}
// What a surface that lets light through writes as its second number: `translucency` (the material's,
// MaterialComponent::translucency) less as it is `thick` (0..1 of its thickness map's), and 0.04, none, for one that lets nothing
// through or is as thick as it gets (a twig drawn among its needles: lit from behind, a dark line through a glowing bough).
float sfeThrough(float translucency, float thick) {
    return max(translucency * (1.0 - clamp(thick, 0.0, 1.0)), 0.04);
}
// How much of the sun that comes through is seen: lit square from behind, and more where the eye looks at the sun through it.
// (0.55 and 1.1: a leaf against the sun glowed no brighter than one lit from the front.) In what colour is the lighting's
// SfeLitSurface::through.
const float kSfeThroughBehind = 0.9;
const float kSfeThroughIntoSun = 1.6;
bool sfeIsThin(vec4 material) {
    return sfeShading(material) == kSfeShadeThin;
}
bool sfeIsGround(vec4 material) {
    return sfeShading(material) == kSfeShadeGround;
}
// Fur's strands or hair's.
bool sfeIsFur(vec4 material) {
    const uint shading = sfeShading(material);
    return shading == kSfeShadeFur || shading == kSfeShadeHair;
}
// Which way hair goes (kSfeShadeHair), root to tip, along the surface that faces `normal`: as a turn round it from a way
// worked out from the normal alone, 0 to 1. Taken back with the normal the G-buffer has.
mat2x3 sfeHairFrame(vec3 normal) {
    const vec3 aside = normalize(abs(normal.y) < 0.9 ? cross(vec3(0.0, 1.0, 0.0), normal) : cross(vec3(1.0, 0.0, 0.0), normal));
    return mat2x3(aside, cross(normal, aside));
}
float sfeHairWayPacked(vec3 normal, vec3 way) {
    const vec2 turn = way * sfeHairFrame(normal);
    return dot(turn, turn) > 1e-10 ? fract(atan(turn.y, turn.x) / 6.2831853 + 1.0) : 0.0;
}
vec3 sfeHairWay(vec3 normal, float packed) {
    const float turn = packed * 6.2831853;
    return sfeHairFrame(normal) * vec2(cos(turn), sin(turn));
}

// The scene's depth buffer is reversed, in 32 bits of float: 1 on the near plane, 0 on the far one, the nearer the larger.
// A float is finest near 0, which is where the hyperbola puts everything far off, so two surfaces a millimetre apart
// stay apart a long way out: kept the usual way, 24 bits with a near plane of 5 cm could not tell apart what lay 4 mm from
// each other at 60 m, and it flickered. It is worked out from w, which is exact, rather than from the z of the projection,
// which has lost those digits already: a vertex shader drawing into the scene's depth says this after setting its
// position. `matrices` stays as it was, for everyone who works anything else out with it, and SceneDepthPass hands them
// the depth the usual way round.
// The temporal resolve's jitter this frame in pixels, as the projection carries it on its z column (RenderSystem: the
// phase's Halton numbers less a half); 0 with the resolve off. Where the shared matrices are declared.
#define SFE_JITTER (-0.5 * matrices.projection[2].xy * matrices.screen.xy)
#define SFE_SCENE_CLIP(position) (position).z = -0.5 * matrices.projection[3][2] - 0.5 * (-matrices.projection[2][2] - 1.0) * (position).w

// A point of clip space (`ndc`, each -1 to 1) in view space, not yet divided by its w, by the inverse of a projection:
// `invProjection` times it, of which only what a projection's inverse has is read, one with its eye in the middle or off it
// (the frame's jitter), or with none (orthographic). The other half of its numbers are noughts, and a walk over the screen
// multiplied each of its steps by them.
vec4 sfeUnprojected(mat4 invProjection, vec3 ndc) {
    return vec4(
        invProjection[0][0] * ndc.x + invProjection[3][0],
        invProjection[1][1] * ndc.y + invProjection[3][1],
        invProjection[2][2] * ndc.z + invProjection[3][2],
        invProjection[2][3] * ndc.z + invProjection[3][3]);
}

// The world position of what the scene shows at `uv`, from SceneDepthPass's copy of the depth buffer and the
// camera's inverse matrices (the jittered ones the G-buffer was drawn with); zero where nothing was drawn. The
// G-buffer used to keep positions in an RGBA32F target of their own, written for every fragment of every
// overdrawn leaf.
vec3 sfeScenePosition(sampler2D sceneDepth, vec2 uv, mat4 invProjection, mat4 invView) {
    float depth = textureLod(sceneDepth, uv, 0.0).r;
    if (depth >= 1.0) {
        return vec3(0.0);
    }
    vec4 viewPos = sfeUnprojected(invProjection, vec3(uv, depth) * 2.0 - 1.0);
    return (invView * vec4(viewPos.xyz / viewPos.w, 1.0)).xyz;
}

// sfeScenePosition for one that reads the depth buffer itself, drawing before SceneDepthPass has made its copy.
vec3 sfeDepthBufferPosition(sampler2D depthBuffer, vec2 uv, mat4 invProjection, mat4 invView) {
    float depth = 1.0 - textureLod(depthBuffer, uv, 0.0).r;
    if (depth >= 1.0) {
        return vec3(0.0);
    }
    vec4 viewPos = sfeUnprojected(invProjection, vec3(uv, depth) * 2.0 - 1.0);
    return (invView * vec4(viewPos.xyz / viewPos.w, 1.0)).xyz;
}

// sfeScenePosition in view space, for a caller that only wants view space: one matrix product instead of the round
// trip through world space. `sky` is set where nothing was drawn, and the position is then the origin's.
vec3 sfeSceneViewPosition(sampler2D sceneDepth, vec2 uv, mat4 invProjection, out bool sky) {
    float depth = textureLod(sceneDepth, uv, 0.0).r;
    sky = depth >= 1.0;
    if (sky) {
        return vec3(0.0);
    }
    vec4 viewPos = sfeUnprojected(invProjection, vec3(uv, depth) * 2.0 - 1.0);
    return viewPos.xyz / viewPos.w;
}

// And for one that reads the depth buffer itself.
vec3 sfeDepthBufferViewPosition(sampler2D depthBuffer, vec2 uv, mat4 invProjection, out bool sky) {
    float depth = 1.0 - textureLod(depthBuffer, uv, 0.0).r;
    sky = depth >= 1.0;
    if (sky) {
        return vec3(0.0);
    }
    vec4 viewPos = sfeUnprojected(invProjection, vec3(uv, depth) * 2.0 - 1.0);
    return viewPos.xyz / viewPos.w;
}




// Value noise in [0, 1] on an integer lattice hash, so both backends see the same field.
uint sfeCellHash(ivec2 cell) {
    uvec2 v = uvec2(cell) * uvec2(1664525u, 1013904223u);
    uint h = v.x ^ (v.y * 747796405u) ^ 2891336453u;
    h ^= h >> 16u;
    h *= 2246822519u;
    h ^= h >> 13u;
    h *= 3266489917u;
    h ^= h >> 16u;
    return h;
}

float sfeValueNoise(vec2 p) {
    vec2 cell = floor(p);
    vec2 f = p - cell;
    // Quintic: the slope is continuous too, so a normal taken from this noise shows no creases along the cells.
    f = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    ivec2 c = ivec2(cell);
    float a = float(sfeCellHash(c) >> 8u) / 16777216.0;
    float b = float(sfeCellHash(c + ivec2(1, 0)) >> 8u) / 16777216.0;
    float d = float(sfeCellHash(c + ivec2(0, 1)) >> 8u) / 16777216.0;
    float e = float(sfeCellHash(c + ivec2(1, 1)) >> 8u) / 16777216.0;
    return mix(mix(a, b, f.x), mix(d, e, f.x), f.y);
}

// How fast sfeValueNoise rises at `p` each way (x and y, a unit of p).
vec2 sfeValueNoiseSlope(vec2 p) {
    vec2 cell = floor(p);
    vec2 t = p - cell;
    vec2 f = t * t * t * (t * (t * 6.0 - 15.0) + 10.0);
    vec2 df = 30.0 * t * t * (t * (t - 2.0) + 1.0);
    ivec2 c = ivec2(cell);
    float a = float(sfeCellHash(c) >> 8u) / 16777216.0;
    float b = float(sfeCellHash(c + ivec2(1, 0)) >> 8u) / 16777216.0;
    float d = float(sfeCellHash(c + ivec2(0, 1)) >> 8u) / 16777216.0;
    float e = float(sfeCellHash(c + ivec2(1, 1)) >> 8u) / 16777216.0;
    return df * vec2(mix(b - a, e - d, f.y), mix(d - a, e - b, f.x));
}

// Octaves of sfeValueNoise, each rotated against the last so the lattice does not show; in [0, 1].
float sfeFbm(vec2 p, int octaves) {
    float sum = 0.0;
    float amp = 0.5;
    float norm = 0.0;
    for (int i = 0; i < octaves; ++i) {
        sum += sfeValueNoise(p) * amp;
        norm += amp;
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + vec2(3.1, 7.7);
        amp *= 0.5;
    }
    return sum / norm;
}

// How fast sfeFbm rises at `p` each way: worked out with the noise itself, a third of what three of it a little apart cost.
vec2 sfeFbmSlope(vec2 p, int octaves) {
    vec2 sum = vec2(0.0);
    float amp = 0.5;
    float norm = 0.0;
    // How the octave's own place goes with `p`, by columns.
    mat2 turned = mat2(1.0);
    for (int i = 0; i < octaves; ++i) {
        sum += (sfeValueNoiseSlope(p) * turned) * amp;
        norm += amp;
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + vec2(3.1, 7.7);
        turned = mat2(1.6, 1.2, -1.2, 1.6) * turned;
        amp *= 0.5;
    }
    return sum / norm;
}

// Rec. 709 luminance, the weighting every pass here already used inline.
float sfeLuma(vec3 color) {
    return dot(color, vec3(0.2126, 0.7152, 0.0722));
}

// How much the surface scatters light under it, 0 to 1, from the G-buffer's normal (shortened by up to half for it) and
// its metalness (gMaterial.r).
float sfeScatters(vec3 gNormalSample, float metallic) {
    return dot(gNormalSample, gNormalSample) < 1e-6 ? 0.0
        : clamp((1.0 - length(gNormalSample)) * 2.0, 0.0, 1.0) * (1.0 - metallic);
}

// Where a pixel moved since last frame, in UV: history belongs at TexCoords - velocity. Both clip positions
// come from unjittered matrices, so a still surface gives exactly zero.
vec2 sfeVelocity(vec4 clipNow, vec4 clipBefore) {
    if (clipNow.w <= 1e-6 || clipBefore.w <= 1e-6) {
        return vec2(0.0);
    }
    vec2 now = clipNow.xy / clipNow.w;
    vec2 before = clipBefore.xy / clipBefore.w;
    return (now - before) * 0.5;
}

// The velocity target: rg the motion (sfeVelocity, read by taa.fs), b how much a material's occlusion map shuts out the
// ambient light (0 none: the clear and every surface without one), a the surface's own shade or its lean (below).
vec4 sfeGBufferVelocity(vec4 clipNow, vec4 clipBefore, float occlusion) {
    return vec4(sfeVelocity(clipNow, clipBefore), clamp(occlusion, 0.0, 1.0), 0.0);
}
// The same, with how much of the sun the surface's own relief shuts out at this pixel, worked out from its height map (a
// ground's stones), which the lighting takes as a shadow in place of the one it reads off the normals (a over 1); below 0
// where the surface worked none out, and the lighting reads it off the normals there as for any other surface (a under 1).
// `lean`: the slope of the smoothed normal, before any map, against the triangle it is drawn over (sfeLeanOf), which the
// lighting takes off what the normals say there: a triangle is flat however its smoothed normal leans.
vec4 sfeGBufferVelocity(vec4 clipNow, vec4 clipBefore, float occlusion, float selfShade, float lean) {
    return vec4(sfeVelocity(clipNow, clipBefore), clamp(occlusion, 0.0, 1.0),
        selfShade < 0.0 ? min(lean / (lean + 1.0), 0.99) : 1.0 + clamp(selfShade, 0.0, 1.0));
}
vec4 sfeGBufferVelocity(vec4 clipNow, vec4 clipBefore, float occlusion, float selfShade) {
    return sfeGBufferVelocity(clipNow, clipBefore, occlusion, selfShade, 0.0);
}
// The lean back from the velocity target's a: none where that is a shade given.
float sfeLeanKept(float a) {
    return a < 1.0 ? a / (1.0 - min(a, 0.99)) : 0.0;
}

// The emissive target: rgb the light a surface gives off itself, its material's `emissive` times its emissive texture
// (sRGB, as the albedo's), added once the surface is lit (deferred_shading.fs); a 1 where that light is a fill of the
// surface's shade, there only and dimmed with the sky's (its material's bit 1024, set by the surface), 0 where it glows.
// None for a material without.
vec4 sfeGBufferEmissive(vec3 emissive, sampler2D map, vec2 uv) {
    if (max(emissive.r, max(emissive.g, emissive.b)) <= 0.0) {
        return vec4(0.0);
    }
    return vec4(emissive * pow(texture(map, uv).rgb, vec3(2.2)), 0.0);
}
// A fill with no picture of its own (bit 2048 of the map mask, GpuMaterialTable): its shade lit in the surface's own colour
// as it is drawn (`albedo`, linear: its maps, its decals, the application's look over it), `share` of it, a fill (alpha 1).
const uint kSfeOwnColourFill = 2048u;
vec4 sfeGBufferOwnFill(vec3 share, vec3 albedo) {
    return vec4(share * albedo, 1.0);
}

#endif

// The per-frame matrices block, one struct every shader reads it by: OpenGL links every shader of a program together
// and rejects a uniform block whose members differ between them. Each shader picks its own set and binding:
// `layout(SFE_SET(s, b), std140) uniform SharedMatrices { SfeRenderMatrices matrices; };`.
#include "sfe_render_matrices.glsl"
