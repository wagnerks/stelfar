#ifndef SFE_GBUFFER_SURFACE_GLSL
#define SFE_GBUFFER_SURFACE_GLSL
// The G-buffer surface of a mesh with the default material shader. g_buffer.fs defines SFE_GBUFFER_CUTOUT and cuts
// the material's alpha out; g_buffer_solid.fs, for materials with nothing to cut, leaves the discard out entirely:
// its mere presence stops the depth test from rejecting hidden fragments before they are shaded. g_buffer_fur.fs defines
// SFE_GBUFFER_FUR: a shell of a furred material's fur (SFE::Fur, after g_buffer_fur.vs), its strands cut out of it and
// each the surface as it is under it, darker down to its root and lit round.
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_decals.glsl"
layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in mat3 TBN;
layout(location = 5) in vec2 TexCoords1;
layout(location = 6) flat in uint vMaterial;
layout(location = 7) in vec4 vClip;
layout(location = 8) in vec4 vPrevClip;
layout(location = 9) in vec3 vSurface;
layout(location = 12) flat in float vPiece;
layout(location = 14) in vec3 vRest;
#ifdef SFE_GBUFFER_FUR
// The shell's height in the fur, 0 at the skin and 1 at the longest strands' tips.
layout(location = 17) flat in float vFurHeight;
#endif

layout(location = 0) out vec4 gMaterial;
layout(location = 1) out vec4 gNormal;
layout(location = 2) out vec4 gAlbedoSpec;
layout(location = 3) out vec4 gVelocity;
layout(location = 4) out vec4 gEmissive;

layout(SFE_SET(1, 1)) uniform sampler2D texture_diffuse1;
layout(SFE_SET(1, 2)) uniform sampler2D normalMap;
layout(SFE_SET(1, 3)) uniform sampler2D texture_specular1;
layout(SFE_SET(1, 4)) uniform sampler2D texture_roughness;
layout(SFE_SET(1, 5)) uniform sampler2D texture_metallic;
layout(SFE_SET(1, 6)) uniform sampler2D texture_subsurface;
layout(SFE_SET(1, 7)) uniform sampler2D triplanarAlbedo;
layout(SFE_SET(1, 8)) uniform sampler2D triplanarNormals;
layout(SFE_SET(1, 9)) uniform sampler2D triplanarAlbedo2;
layout(SFE_SET(1, 10)) uniform sampler2D triplanarNormals2;
layout(SFE_SET(1, 11)) uniform sampler2D texture_occlusion;
layout(SFE_SET(1, 12)) uniform sampler2D texture_emissive;
// The relief's heights (SfeMaterial::relief, channel 0), in red.
layout(SFE_SET(1, 17)) uniform sampler2D texture_height;
#ifdef SFE_GBUFFER_FUR
// How long the fur is, a share of its length, in red (white by default).
layout(SFE_SET(1, 18)) uniform sampler2D texture_fur;
#endif

// The camera and the sun, for the relief. A shader that includes this file and declares the block itself declares it
// under the same guard.
#ifndef SFE_SHARED_MATRICES_DECLARED
#define SFE_SHARED_MATRICES_DECLARED
layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;   // named as g_buffer.vs names it: OpenGL links the two and wants the block alike
};
#endif

#include "sfe_relief.glsl"
#include "sfe_fragment_pixels.glsl"
#include "sfe_from_eye.glsl"
#include "sfe_surface_steps.glsl"

#define pc sfeMaterials[vMaterial]

// The first set's texture coordinates as the surface reads its maps by them: tiled by the material's uvScale and moved by
// its relief's parallax (sfeSurfaceRelief), with the derivatives of where they were before they were moved -- every map
// read at a moved place is read with those (sfeMap), the moved ones jumping where the eye's ray goes over an edge of the
// relief. Set first thing in main.
vec2 sfeUv0;
vec2 sfeUv0Dx;
vec2 sfeUv0Dy;

// The levels a map read by its implicit derivatives is read finer by: where the temporal resolve draws the render up
// (matrices.detail.x), and by the fragment's size (sfeFragmentPixels).
float sfeMapBias() {
#ifdef SFE_COARSE_SHADING
    const vec2 pixels = sfeFragmentPixels();
    return matrices.detail.x - log2(min(pixels.x, pixels.y));
#else
    return matrices.detail.x;
#endif
}
// How much of the sun the relief shuts out here (sfeReliefShadow, times the material's shade), below 0 for none worked
// out; and metres along the eye's ray from the mesh to where it met the relief.
float sfeReliefShade = -1.0;
float sfeReliefAlong = 0.0;

bool inRect(vec2 uv, vec4 rect) {
    return all(greaterThanEqual(uv, rect.xy)) && all(lessThanEqual(uv, rect.zw));
}

// A texture projected along the model's axes, weighted towards the axis the surface faces, its normals blended as
// whiteout: the albedo and the world normal.
// `rotated` swaps each projection's u and v, and the normal map's x and y with them.
void sfeTriplanar(sampler2D albedo, sampler2D normals, float repeat, bool rotated, inout vec3 colour, inout vec3 Nw) {
    vec3 n = normalize(TBN[2]);
    vec3 w = pow(abs(n), vec3(4.0));
    w /= w.x + w.y + w.z;
    vec3 side = vec3(n.x < 0.0 ? -1.0 : 1.0, n.y < 0.0 ? -1.0 : 1.0, n.z < 0.0 ? -1.0 : 1.0);
    vec3 p = vSurface * repeat;
    vec2 uvX = vec2(p.z * side.x, p.y);
    vec2 uvY = vec2(p.x * side.y, p.z);
    vec2 uvZ = vec2(-p.x * side.z, p.y);
    if (rotated) {
        uvX = uvX.yx;
        uvY = uvY.yx;
        uvZ = uvZ.yx;
    }
    const float bias = sfeMapBias();
    colour = texture(albedo, uvX, bias).rgb * w.x + texture(albedo, uvY, bias).rgb * w.y + texture(albedo, uvZ, bias).rgb * w.z;
    vec3 tX = texture(normals, uvX, bias).xyz * 2.0 - 1.0;
    vec3 tY = texture(normals, uvY, bias).xyz * 2.0 - 1.0;
    vec3 tZ = texture(normals, uvZ, bias).xyz * 2.0 - 1.0;
    // OpenGL's green, up the picture, as a model's normal map: against each projection's v.
    tX.y = -tX.y;
    tY.y = -tY.y;
    tZ.y = -tZ.y;
    if (rotated) {
        tX.xy = tX.yx;
        tY.xy = tY.yx;
        tZ.xy = tZ.yx;
    }
    tX.x *= side.x;
    tY.x *= side.y;
    tZ.x *= -side.z;
    tX = vec3(tX.xy + n.zy, abs(tX.z) * n.x);
    tY = vec3(tY.xy + n.xz, abs(tY.z) * n.y);
    tZ = vec3(tZ.xy + n.xy, abs(tZ.z) * n.z);
    Nw = normalize(tX.zyx * w.x + tY.xzy * w.y + tZ.xyz * w.z);
}

vec2 uvOf(uint bit) {
    return ((uint(pc.uvSel + 0.5) & bit) != 0u) ? TexCoords1 : sfeUv0;
}

// A map of the material's read where the bit's set puts it: the first set's with the derivatives of its unmoved place.
vec4 sfeMap(sampler2D map, uint bit) {
    if ((uint(pc.uvSel + 0.5) & bit) != 0u) {
        return texture(map, TexCoords1, sfeMapBias());
    }
    // Read finer where the temporal resolve draws the render up (matrices.detail.x, RenderSystem): as the picture's own
    // pixel would read it, the resolve gathering the detail over the frames.
    const float finer = exp2(matrices.detail.x);
    return textureGrad(map, sfeUv0, sfeUv0Dx * finer, sfeUv0Dy * finer);
}

// The first set's coordinates tiled, and moved by the relief's parallax where it has one: sfeUv0 and its derivatives,
// sfeReliefShade, sfeReliefAlong. Its derivatives are taken first, before anything a pixel decides by itself. Where the
// mesh is displaced by the relief (flag 4) the parallax takes only what the displacement leaves, far off.
void sfeSurfaceRelief() {
    sfeUv0 = TexCoords * pc.uvScale;
    const vec2 pixels = sfeFragmentPixels();
    sfeUv0Dx = dFdx(TexCoords) * pc.uvScale / pixels.x;
    sfeUv0Dy = dFdy(TexCoords) * pc.uvScale / pixels.y;
    SfeReliefFrame frame = sfeReliefFrame(vSurface, sfeUv0, TBN[2]);
    float depth = pc.relief.x;
    if (depth <= 0.0) {
        return;
    }
    uint flags = uint(pc.relief2.y + 0.5);
    vec3 toEye = matrices.invView[3].xyz - FragPos;
    float distance = length(toEye);
    toEye /= max(distance, 1e-6);
    float share = (flags & 1u) != 0u ? 1.0 : 0.0;
    if ((flags & 4u) != 0u) {
        share *= 1.0 - sfeReliefDisplaced(distance, pc.relief2.w);
    }
    float mid = pc.relief.y;
    float steps = pc.relief.z;
    // The height map's channel (kSfeHeightChannel), and 4 more where it is read the other way up (flag 8).
    int component = sfeChannelIndex(pc.channels, kSfeHeightChannel) | ((flags & 8u) != 0u ? 4 : 0);
    SfeReliefHit hit;
    hit.uv = sfeUv0;
    hit.along = 0.0;
    hit.height = sfeReliefAt(texture_height, component, sfeUv0, sfeUv0Dx, sfeUv0Dy);
    if (share > 0.0) {
        hit = sfeReliefParallax(texture_height, component, sfeUv0, sfeUv0Dx, sfeUv0Dy, frame, toEye, depth * share, mid, steps);
    }
    sfeUv0 = hit.uv;
    sfeReliefAlong = hit.along;
    // Its own shadow towards the sun, over the whole depth whether the mesh or the parallax carries it.
    if (pc.relief.w > 0.0 && matrices.sun.w > 0.5) {
        float shut = sfeReliefShadow(texture_height, component, hit, sfeUv0Dx, sfeUv0Dy, frame, matrices.sun.xyz, depth, steps);
        sfeReliefShade = shut * pc.relief.w;
    }
}

// The application's own say over the surface (sfe_user_surface.glsl: sfeUserSurface and sfeUserSurfaceLate) and over
// which texels of a dissolving piece stay (sfe_user_dissolve.glsl), each a file an application stands in for with one
// of the same name in its content's shaders/. Included here, after everything above, which their bodies may read: the
// inputs, the material's textures, its entry pc and uvOf.
#include "sfe_user_surface.glsl"
#include "sfe_user_dissolve.glsl"

#ifdef SFE_GBUFFER_FUR
// A shell's strand at this pixel: a strand a cell of the first set's coordinates, `density` cells a unit of them, at a
// place in its cell and of a length of its own (the FUR map's there, a share of `length`, less or more by chance), as
// thick as `thickness` of its cell at its root and tapering to nothing at its tip; the nearest of the strands of the
// cell and its eight neighbours. Never less than a pixel across: further off, the strands thicken to it rather than
// shimmer. `across` is where the pixel is across the strand (-1..1 each way), `tone` its own shade.
struct SfeFurStrand {
    bool hit;
    vec2 across;
    float tone;
};

// Three numbers 0..1 of a cell, the same every frame (a PCG of its integer place).
vec3 sfeFurHash(vec2 cell) {
    uvec3 v = uvec3(ivec3(int(cell.x), int(cell.y), int(cell.x) ^ int(cell.y)) + 65536);
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return vec3(v) * (1.0 / 4294967296.0);
}

SfeFurStrand sfeFurStrand(float h) {
    SfeFurStrand strand = SfeFurStrand(false, vec2(0.0), 1.0);
    float density = pc.fur.z;
    vec2 place = sfeUv0 * density;
    // A pixel's size in cells: a strand is never thinner than it.
    float pixel = max(length(sfeUv0Dx), length(sfeUv0Dy)) * density;
    vec2 cell = floor(place);
    float nearest = 1.0;
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            vec2 c = cell + vec2(float(i), float(j));
            vec3 r = sfeFurHash(c);
            vec2 centre = c + 0.15 + 0.7 * r.xy;
            // Its own length, a share of the fur's there: shorter ones among the long ones.
            float own = sfeChannel(pc.channels, textureLod(texture_fur, centre / density, 0.0), kSfeFurChannel) * mix(0.55, 1.0, r.z);
            if (h > own) {
                continue;
            }
            float radius = max(0.5 * pc.fur.w * (1.0 - h / max(own, 1e-3)), 0.6 * pixel);
            vec2 offset = place - centre;
            float d = length(offset) / radius;
            if (d < nearest) {
                nearest = d;
                strand.hit = true;
                strand.across = offset / radius;
                strand.tone = mix(0.85, 1.1, fract(r.z * 7.0));
            }
        }
    }
    return strand;
}
#endif

// The slope of the smoothed normal against the triangle at `at`: none over a flat face, much towards the corners of a
// coarse round thing's.
float sfeLeanOf(vec3 smoothed, vec3 at) {
    const vec3 across = cross(dFdx(at), dFdy(at));
    const float size = length(across);
    if (!(size > 0.0)) {
        return 0.0;
    }
    const float along = min(abs(dot(smoothed, across)) / size, 1.0);
    return sqrt(1.0 - along * along) / max(along, 0.01);
}

void main() {
    // First: their derivatives before any pixel of the quad has gone its own way.
    sfeTakeSteps(sfeWayFromEye(dFdx(vClip)), sfeWayFromEye(dFdy(vClip)));
    sfeSurfaceRelief();
    const float lean = sfeLeanOf(normalize(TBN[2]), FragPos);
    if (sfeNearFaded(gl_FragCoord)) {
        discard;
    }
#ifdef SFE_GBUFFER_FUR
    // Only where a strand is: the rest of the shell is not there.
    SfeFurStrand strand = sfeFurStrand(vFurHeight);
    if (!strand.hit) {
        discard;
    }
#endif
#ifdef SFE_GBUFFER_RELIEF_DEPTH
    // Where the eye's ray met the relief (SFE::Relief::depthOffset): what stands in the surface goes into the relief there,
    // not into the flat mesh. As the depth buffer keeps it (SFE_SCENE_CLIP).
    {
        vec3 met = FragPos + normalize(FragPos - matrices.invView[3].xyz) * sfeReliefAlong;
        vec4 reliefClip = matrices.PV * vec4(met, 1.0);
        SFE_SCENE_CLIP(reliefClip);
        gl_FragDepth = reliefClip.w > 1e-6 ? reliefClip.z / reliefClip.w : gl_FragCoord.z;
    }
#endif
#ifdef SFE_GBUFFER_DEPTH
    // A game's own depth for the surface: a shader that defines SFE_GBUFFER_DEPTH declares sfeSurfaceDepth before
    // including this file and defines it after. It returns the depth to keep for the pixel -- for a surface its vertex
    // shader moved, worked out exactly per pixel rather than between moved vertices.
    gl_FragDepth = sfeSurfaceDepth();
#endif
    uint maps = uint(pc.mapMask + 0.5);
    vec2 uvDiff = uvOf(1u);
    vec2 uvNrm = uvOf(2u);
    vec2 uvSpec = uvOf(4u);
    vec2 uvRough = uvOf(8u);
    vec2 uvMetal = uvOf(16u);
    vec2 uvSss = uvOf(32u);
    vec2 uvAo = uvOf(64u);

    // Filtered, not level 0: reading the mask at the top level made the coverage of a distant character
    // depend on which single texel the jitter happened to land on. The level is the hardware's, so the
    // anisotropic filter still applies and the two backends pick it the same way.
    float diffLod = textureQueryLod(texture_diffuse1, (uint(pc.uvSel + 0.5) & 1u) != 0u ? TexCoords1 : TexCoords * pc.uvScale).y;
    // Read once: the mask, the albedo and the edge search below all start from it.
    vec4 diffuseSample = sfeMap(texture_diffuse1, 1u);
    float mask = diffuseSample.a;
    if ((maps & 8u) != 0u && mask > 0.99) {
        mask = max(sfeChannel(pc.channels, sfeMap(texture_specular1, 4u), kSfeSpecularChannel),
                   sfeChannel(pc.channels, sfeMap(texture_roughness, 8u), kSfeRoughnessChannel));
    }
    uint uvBits = uint(pc.uvSel + 0.5);
    if ((uvBits & 1u) == 0u && (uvBits & 6u) != 0u) {
        mask = min(mask, texture(texture_diffuse1, TexCoords1, sfeMapBias()).a);
    }
#ifdef SFE_GBUFFER_STYLE_MASK
    // A game's own look over what is cut out: sfeStyleMask, declared before this file is included and defined after,
    // gets the texture and the mask as read, and returns the mask to cut by.
    mask = sfeStyleMask(texture_diffuse1, uvDiff, diffLod, mask);
#endif
#ifdef SFE_GBUFFER_CUTOUT
    float cutoutFade = sfeCutoutFade(texture_diffuse1, diffLod);
    if (pc.alphaCutoff > 1.0) {
        float cov = mix(clamp(pc.alphaCutoff - 1.0, 0.05, 1.0), 1.0, cutoutFade);
        mask = min(mask, cov);
        float d = sfeCutoutDither(texture_diffuse1, uvDiff, diffLod);
        if (mask < d) {
            discard;
        }
    } else if (pc.alphaCutoff > 0.0 && mask < pc.alphaCutoff * (1.0 - cutoutFade)) {
        discard;
    }
#endif
    vec4 diff = diffuseSample;
    if (pc.alphaCutoff > 0.0) {
        diff.rgb = sfeMaskedAlbedo(texture_diffuse1, uvDiff, diffuseSample);
    }

    gNormal.a = 0.0;

    vec3 nSample = sfeNormalTexel(pc.channels, sfeMap(normalMap, 2u));
    vec3 Nw;
    // 1 where the map says nothing: then only the geometry spreads the normal inside the pixel.
    float normalLen = 1.0;
    if (dot(nSample, nSample) < 0.02) {
        Nw = normalize(TBN[2]);
    } else {
        vec3 nts = nSample * 2.0 - 1.0;
        // A model's normal map is OpenGL's, as glTF has it and as Blender, the packs and the image models write it: its
        // green up the picture. The coordinates run from the top left and the bitangent (MikkTSpace's) along +v, down
        // the picture, so the green is against it.
        nts.y = -nts.y;
        // Before normalising: the mip handed back an average of several texels, and how much shorter that
        // average is says how much the normals under this pixel disagree.
        normalLen = min(1.0, length(nts));
        Nw = normalize(TBN * nts);
    }
    if (pc.clearcoat > 0.5) {
        Nw = normalize(TBN[2]);
    } else if (pc.clearcoat > 0.01) {
        Nw = normalize(mix(Nw, normalize(TBN[2]), pc.clearcoat));
    }
    // The triplanar textures where the coordinates fall in their rectangles; one pixel reads one of them at most.
    bool triplanar = false;
    if (pc.triplanarRepeat > 0.0 && inRect(TexCoords, pc.triplanarUv)) {
        sfeTriplanar(triplanarAlbedo, triplanarNormals, pc.triplanarRepeat, (uint(pc.triplanarRotated + 0.5) & 1u) != 0u, diff.rgb, Nw);
        triplanar = true;
    } else if (pc.triplanarRepeat2 > 0.0 && inRect(TexCoords, pc.triplanarUv2)) {
        sfeTriplanar(triplanarAlbedo2, triplanarNormals2, pc.triplanarRepeat2, (uint(pc.triplanarRotated + 0.5) & 2u) != 0u, diff.rgb, Nw);
        triplanar = true;
    }

    // What is seen faces the eye: a normal looking away from it is mirrored into its half (sfeScatterSeenSide's way). Such
    // are the inside of a thin sheet, lit as if from its other side, and a steep fold, whose normals run on past the edge
    // the triangles stop at: as edge-on as can be, it mirrored all the picture in place of its own colour. A cut-out has a
    // rule of its own below.
    if (pc.alphaCutoff <= 0.0) {
        const vec3 toEye = -normalize(sfeWayFromEye(vClip));
        Nw = normalize(Nw - 2.0 * min(dot(Nw, toEye), 0.0) * toEye);
    }

#ifdef SFE_GBUFFER_STYLE
    // A game's own look over the surface: a shader that defines SFE_GBUFFER_STYLE declares sfeStyleSurface before
    // including this file and defines it after. It gets the colour as read, the normal, and the coat written below with
    // its last channel, and the shading model (sfe.glsl's kSfeShade..., sfeGBufferMaterial: kSfeShadeLit as it comes;
    // of kSfeShadeHair the coat is its sheen and TBN[0] the way it goes, of kSfeShadeGlint how much of the flash it has),
    // and turns them into its look before anything below is worked out from them.
    float coat = pc.clearcoat;
    float coatRough = pc.clearcoatRough;
    uint shading = kSfeShadeLit;
    sfeStyleSurface(texture_diffuse1, uvDiff, diffLod, diff.rgb, Nw, coat, coatRough, shading);
#else
    uint shading = kSfeShadeLit;
    float coat = pc.clearcoat;
    const float coatRough = pc.clearcoatRough;
#endif
    vec3 linAlb = pow(diff.rgb, vec3(2.2)) * pc.tint;
    float roughness = pc.matRoughness;
    if ((maps & 1u) != 0u) {
        roughness = sfeChannel(pc.channels, sfeMap(texture_roughness, 8u), kSfeRoughnessChannel);
    } else if ((maps & 4u) != 0u) {
        roughness = 1.0 - sfeChannel(pc.channels, sfeMap(texture_specular1, 4u), kSfeSpecularChannel);
    }
    float metallic = pc.matMetallic;
    if ((maps & 2u) != 0u) {
        metallic = sfeChannel(pc.channels, sfeMap(texture_metallic, 16u), kSfeMetallicChannel);
    }
    // The application's own look over the surface (sfe_user_surface.glsl): the colour, the normal, the roughness and
    // the metalness as the maps give them, changed before anything below is worked out from them.
    sfeDecals(uint(pc.decalSet + 0.5), vRest, FragPos, normalize(TBN[2]), linAlb, Nw, roughness, metallic);
    const vec3 decaled = linAlb;
    sfeUserSurface(linAlb, Nw, roughness, metallic);
#ifdef SFE_GBUFFER_CUTOUT
    // A piece of a cut-out material dissolving (SfeMaterial::dissolve, the pieces whose vPiece is under it): a texel the
    // application keeps (sfe_user_dissolve.glsl) stays, in the colour it gives it, and the rest are gone.
    if (pc.alphaCutoff > 0.0 && vPiece < pc.dissolve) {
        if (!sfeUserDissolveKeeps(linAlb)) {
            discard;
        }
        linAlb = sfeUserDissolved(linAlb);
    }
#endif
    const bool cutout = pc.alphaCutoff > 0.0;
    // Cut-out surfaces (leaves, grass cards) scatter nothing under the skin: their subsurface map is not even read.
    float sss = 0.0;
    if (cutout) {
        Nw = normalize(TBN[2]);
        // A cut-out bounding a body (bit 256, MaterialComponent::thickness) seen from behind is that body's inside.
        if ((maps & 256u) != 0u && !gl_FrontFacing) {
            Nw = -Nw;
        }
    }
    else {
        // Where the material bounds a body light comes through (bit 256) the map is how thick that body is, read below.
        if ((maps & 256u) == 0u) {
            sss = sfeMap(texture_subsurface, 32u).r;
            if (sss < 0.001) {
                sss = sfeMap(texture_subsurface, 32u).a;
            }
        }
        // Skin scatters as much as the material says it is skin (MaterialComponent::skin), each texel as the application
        // has it (sfeUserSkin); nothing else does, however brown: earth, bark, wood, a hide. Lighting and the SSS pass read
        // the result from the normal's length.
        if (pc.skin > 0.0) {
            sss = max(sss, sfeUserSkin(linAlb, pc.skin));
        }
        // An eye is no skin, however warm its white: the scatter spread the ball over the lids as pale copies of its corner,
        // and the lids over the ball.
        if (shading == kSfeShadeEye) {
            sss = 0.0;
        }
    }
#ifdef SFE_GBUFFER_FUR
    // Darker down among the strands, where less of the light gets in, each strand a shade of its own; its normal leant
    // round it, out to its side: a round strand catches the light on one side.
    linAlb *= mix(1.0 - pc.fur2.y, 1.0, vFurHeight) * strand.tone;
    {
        vec3 T = TBN[0];
        vec3 B = TBN[1];
        if (dot(T, T) > 1e-6 && dot(B, B) > 1e-6) {
            Nw = normalize(Nw + 0.6 * (normalize(T) * strand.across.x + normalize(B) * strand.across.y));
        }
    }
#endif
    gNormal.xyz = Nw * (1.0 - 0.5 * clamp(sss, 0.0, 1.0));

    gAlbedoSpec.rgb = linAlb;

    roughness = mix(roughness, max(roughness, 0.62), clamp(sss, 0.0, 1.0));
    if (pc.clearcoat > 0.5) {
        roughness = 0.48;
    }
    metallic *= 1.0 - clamp(pc.clearcoat, 0.0, 1.0);
    if ((maps & 8u) != 0u) {
        metallic = 0.0;
    }

    float specF = pc.specFactor;
    if ((maps & 1u) != 0u && (maps & 4u) != 0u) {
        specF *= sfeChannel(pc.channels, sfeMap(texture_specular1, 4u), kSfeSpecularChannel);
    }
    // The application's last word on the roughness, the metalness, the specular factor and the coat
    // (sfe_user_surface.glsl), before the clamps they are written with.
    sfeUserSurfaceLate(roughness, metallic, specF, coat);

    gAlbedoSpec.a = clamp(sfeFilteredRoughness(Nw, roughness, normalLen), 0.04, 1.0);
    // A coat's roughness: the coat the surface has here, its material's or one given it on the way (sfeStyleSurface).
    // Else how much light comes through it, under no coat: less where a body is thick (its thickness in the subsurface's
    // place). A thin sheet (bit 16) is shaded as one.
    const bool body = (maps & 256u) != 0u;
    float lastChannel = coat < 0.5 / 31.0 ? sfeThrough(pc.relief2.x, body ? sfeMap(texture_subsurface, 32u).g : 0.0)
        : clamp(coatRough, 0.04, 1.0);
    if (shading == kSfeShadeHair) {
        lastChannel = sfeHairWayPacked(normalize(Nw), TBN[0]);
    }
    if (shading == kSfeShadeLit && pc.clearcoat < 0.01 && (maps & 16u) != 0u) {
        shading = kSfeShadeThin;
    }
    // A furred material's skin and strands, with no coat of their own, are fur's (kSfeShadeFur).
    if (shading == kSfeShadeLit && pc.fur.x > 0.0 && coat < 0.5 / 31.0) {
        shading = kSfeShadeFur;
    }
    gMaterial = sfeGBufferMaterial(metallic, specF, shading, sfeTakesShare(shading) ? coat : 0.0, lastChannel);
#ifdef SFE_GBUFFER_FUR
    // Low among the strands the sky's light is shut out as well, over what the occlusion map shuts out.
    float furOpen = 1.0 - 0.5 * (1.0 - vFurHeight) * pc.fur2.y;
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 1.0 - sfeChannel(pc.channels, sfeMap(texture_occlusion, 64u), kSfeOcclusionChannel) * furOpen, sfeReliefShade, lean);
#else
    gVelocity = sfeGBufferVelocity(vClip, vPrevClip, 1.0 - sfeChannel(pc.channels, sfeMap(texture_occlusion, 64u), kSfeOcclusionChannel), sfeReliefShade, lean);
#endif
    // A body's inside (a cut-out of bit 256 seen from behind) lies in its own shade: none of the light its outside gives off.
    const bool inside = cutout && (maps & 256u) != 0u && !gl_FrontFacing;
    const vec3 ownLight = inside ? vec3(0.0) : vec3(pc.emissiveR, pc.emissiveG, pc.emissiveB);
    if ((maps & kSfeOwnColourFill) != 0u) {
        // A fill with no picture of its own: the shade in the colour the surface is drawn in here, decals and all.
        gEmissive = sfeGBufferOwnFill(ownLight, linAlb);
    } else {
        gEmissive = sfeGBufferEmissive(ownLight, texture_emissive, uvOf(128u));
        // Under a decal the light the surface gives off is the decal's colour, as paint over a glowing surface glows in
        // its own colour: the light of its own texture under it shone through a decal laid over it (a dark patch of bark
        // over a light bark that gives off a little of its colour showed the light bark's marks through it).
        gEmissive.rgb = mix(gEmissive.rgb, ownLight * decaled, sfeDecalCovered);
        // Bit 1024: that light is a fill of its shade, dimmed with the sky's (MaterialComponent::fillLight).
        gEmissive.a = (maps & 1024u) != 0u ? 1.0 : 0.0;
    }
#ifdef SFE_GBUFFER_GLOW
    // A game's own light of the surface, in place of its material's: a shader that defines SFE_GBUFFER_GLOW declares
    // sfeSurfaceGlow before including this file and defines it after. It gets the first set's coordinates and how far they go
    // across one pixel of the finished picture each way, and returns the light the surface gives off there (a lit screen's
    // picture; sfe_agx.glsl's sfeLightShownAs has it seen as it was drawn).
    {
        const float finer = exp2(matrices.detail.x);
        gEmissive = vec4(sfeSurfaceGlow(sfeUv0, sfeUv0Dx * finer, sfeUv0Dy * finer), 0.0);
    }
#endif
}

#endif
