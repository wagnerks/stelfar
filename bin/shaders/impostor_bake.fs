#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_decals.glsl"
#include "sfe_impostor.glsl"
// A shape's part's surface into its impostor's frames (impostor_bake.vs): the G-buffer's default surface
// (sfe_gbuffer_surface.glsl) as the material makes it -- its colour map times its tint, its alpha cut out, its normal map,
// its triplanar textures, its roughness and metalness, its occlusion map, its decals, a dissolving piece gone or kept as
// the application keeps it (sfe_user_dissolve.glsl) -- with nothing of a copy's or a moment's: no near fade, no relief, no
// fur, nothing of the application's own surface hook, which the impostor's draw has its say with (impostor.fs). Every
// map read at the level its texels show at in the frame, as the G-buffer would read it there.
layout(location = 0) in vec3 vPos;
layout(location = 1) in vec2 vUv;
layout(location = 2) in mat3 vTBN;
layout(location = 5) in vec2 vUv1;
layout(location = 6) in float vDepth;
layout(location = 7) flat in float vPiece;

SFE_PUSH_BLOCK ImpostorBake {
    vec4 sphere;
    uint flags;
    uint material;
    uint part;
    uint pad;
} bake;

layout(location = 0) out vec4 bColour;   // linear albedo (its target's format sRGB), and 1 where it is
layout(location = 1) out vec4 bShape;    // the normal in the shape's space, 0..1, and the depth towards the frame's eye, 0..1
layout(location = 2) out vec4 bSurface;  // roughness, metalness, the occlusion map's openness, the part over 255

layout(SFE_SET(1, 1)) uniform sampler2D texture_diffuse1;
layout(SFE_SET(1, 2)) uniform sampler2D normalMap;
layout(SFE_SET(1, 3)) uniform sampler2D texture_specular1;
layout(SFE_SET(1, 4)) uniform sampler2D texture_roughness;
layout(SFE_SET(1, 5)) uniform sampler2D texture_metallic;
layout(SFE_SET(1, 7)) uniform sampler2D triplanarAlbedo;
layout(SFE_SET(1, 8)) uniform sampler2D triplanarNormals;
layout(SFE_SET(1, 9)) uniform sampler2D triplanarAlbedo2;
layout(SFE_SET(1, 10)) uniform sampler2D triplanarNormals2;
layout(SFE_SET(1, 11)) uniform sampler2D texture_occlusion;

#define pc sfeMaterials[bake.material]
#include "sfe_user_dissolve.glsl"

vec2 sfeBakeUv0;

bool sfeBakeInRect(vec2 uv, vec4 rect) {
    return all(greaterThanEqual(uv, rect.xy)) && all(lessThanEqual(uv, rect.zw));
}

// A map of the material's read where the bit's set puts it (SfeMaterial::uvSel).
vec4 sfeBakeMap(sampler2D map, uint bit) {
    return texture(map, (uint(pc.uvSel + 0.5) & bit) != 0u ? vUv1 : sfeBakeUv0);
}

// sfe_gbuffer_surface.glsl's sfeTriplanar, in the shape's space: what it lays by is where on the model a point is, which
// a copy standing at the origin has as its world.
void sfeBakeTriplanar(sampler2D albedo, sampler2D normals, float repeat, bool rotated, inout vec3 colour, inout vec3 Nw) {
    vec3 n = normalize(vTBN[2]);
    vec3 w = pow(abs(n), vec3(4.0));
    w /= w.x + w.y + w.z;
    vec3 side = vec3(n.x < 0.0 ? -1.0 : 1.0, n.y < 0.0 ? -1.0 : 1.0, n.z < 0.0 ? -1.0 : 1.0);
    vec3 p = vPos * repeat;
    vec2 uvX = vec2(p.z * side.x, p.y);
    vec2 uvY = vec2(p.x * side.y, p.z);
    vec2 uvZ = vec2(-p.x * side.z, p.y);
    if (rotated) {
        uvX = uvX.yx;
        uvY = uvY.yx;
        uvZ = uvZ.yx;
    }
    colour = texture(albedo, uvX).rgb * w.x + texture(albedo, uvY).rgb * w.y + texture(albedo, uvZ).rgb * w.z;
    vec3 tX = texture(normals, uvX).xyz * 2.0 - 1.0;
    vec3 tY = texture(normals, uvY).xyz * 2.0 - 1.0;
    vec3 tZ = texture(normals, uvZ).xyz * 2.0 - 1.0;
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

void main() {
    sfeBakeUv0 = vUv * pc.uvScale;
    uint maps = uint(pc.mapMask + 0.5);
    uint uvBits = uint(pc.uvSel + 0.5);
    vec2 uvDiff = (uvBits & 1u) != 0u ? vUv1 : sfeBakeUv0;
    float diffLod = textureQueryLod(texture_diffuse1, uvDiff).y;
    vec4 diffuseSample = sfeBakeMap(texture_diffuse1, 1u);
    float mask = diffuseSample.a;
    if ((maps & 8u) != 0u && mask > 0.99) {
        mask = max(sfeChannel(pc.channels, sfeBakeMap(texture_specular1, 4u), kSfeSpecularChannel),
                   sfeChannel(pc.channels, sfeBakeMap(texture_roughness, 8u), kSfeRoughnessChannel));
    }
    if ((uvBits & 1u) == 0u && (uvBits & 6u) != 0u) {
        mask = min(mask, texture(texture_diffuse1, vUv1).a);
    }
    // Cut out as the G-buffer cuts it: a dithered cut-out by its stipple, the rest by the cutoff.
    float cutoutFade = sfeCutoutFade(texture_diffuse1, diffLod);
    if (pc.alphaCutoff > 1.0) {
        float cov = mix(clamp(pc.alphaCutoff - 1.0, 0.05, 1.0), 1.0, cutoutFade);
        if (min(mask, cov) < sfeCutoutDither(texture_diffuse1, uvDiff, diffLod)) {
            discard;
        }
    }
    else if (pc.alphaCutoff > 0.0 && mask < pc.alphaCutoff * (1.0 - cutoutFade)) {
        discard;
    }
    vec4 diff = diffuseSample;
    if (pc.alphaCutoff > 0.0) {
        diff.rgb = sfeMaskedAlbedo(texture_diffuse1, uvDiff, diffuseSample);
    }

    vec3 nSample = sfeNormalTexel(pc.channels, sfeBakeMap(normalMap, 2u));
    vec3 Nw;
    if (dot(nSample, nSample) < 0.02 || dot(vTBN[0], vTBN[0]) < 1e-8) {
        Nw = normalize(vTBN[2]);
    }
    else {
        vec3 nts = nSample * 2.0 - 1.0;
        nts.y = -nts.y;
        Nw = normalize(vTBN * nts);
    }
    if (pc.clearcoat > 0.5) {
        Nw = normalize(vTBN[2]);
    }
    else if (pc.clearcoat > 0.01) {
        Nw = normalize(mix(Nw, normalize(vTBN[2]), pc.clearcoat));
    }
    if (pc.triplanarRepeat > 0.0 && sfeBakeInRect(vUv, pc.triplanarUv)) {
        sfeBakeTriplanar(triplanarAlbedo, triplanarNormals, pc.triplanarRepeat, (uint(pc.triplanarRotated + 0.5) & 1u) != 0u, diff.rgb, Nw);
    }
    else if (pc.triplanarRepeat2 > 0.0 && sfeBakeInRect(vUv, pc.triplanarUv2)) {
        sfeBakeTriplanar(triplanarAlbedo2, triplanarNormals2, pc.triplanarRepeat2, (uint(pc.triplanarRotated + 0.5) & 2u) != 0u, diff.rgb, Nw);
    }
    vec3 linAlb = pow(diff.rgb, vec3(2.2)) * pc.tint;
    float roughness = pc.matRoughness;
    if ((maps & 1u) != 0u) {
        roughness = sfeChannel(pc.channels, sfeBakeMap(texture_roughness, 8u), kSfeRoughnessChannel);
    }
    else if ((maps & 4u) != 0u) {
        roughness = 1.0 - sfeChannel(pc.channels, sfeBakeMap(texture_specular1, 4u), kSfeSpecularChannel);
    }
    float metallic = pc.matMetallic;
    if ((maps & 2u) != 0u) {
        metallic = sfeChannel(pc.channels, sfeBakeMap(texture_metallic, 16u), kSfeMetallicChannel);
    }
    // The model's own decals (a set laid on the model, by its rest position); the world's lie where a copy stands, which
    // a shape's frames, every copy's, cannot hold.
    uint decals = uint(pc.decalSet + 0.5);
    if (decals != kSfeWorldDecals) {
        sfeDecals(decals, vPos, vPos, normalize(vTBN[2]), linAlb, Nw, roughness, metallic);
    }
    bool cutout = pc.alphaCutoff > 0.0;
    // A dissolving piece: kept in the colour the application gives it, or gone.
    if (cutout && vPiece < pc.dissolve) {
        if (!sfeUserDissolveKeeps(linAlb)) {
            discard;
        }
        linAlb = sfeUserDissolved(linAlb);
    }
    if (cutout) {
        Nw = normalize(vTBN[2]);
    }
    roughness = pc.clearcoat > 0.5 ? 0.48 : roughness;
    metallic *= 1.0 - clamp(pc.clearcoat, 0.0, 1.0);
    if ((maps & 8u) != 0u || cutout) {
        metallic = 0.0;
    }
    float open = sfeChannel(pc.channels, sfeBakeMap(texture_occlusion, 64u), kSfeOcclusionChannel);

    bColour = vec4(linAlb, 1.0);
    bShape = vec4(Nw * 0.5 + 0.5, clamp(vDepth * 0.5 + 0.5, 0.0, 1.0));
    bSurface = vec4(clamp(roughness, 0.0, 1.0), clamp(metallic, 0.0, 1.0), clamp(open, 0.0, 1.0), float(min(bake.part, 255u)) / 255.0);
}
