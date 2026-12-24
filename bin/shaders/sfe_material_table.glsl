#ifndef SFE_MATERIAL_TABLE_GLSL
#define SFE_MATERIAL_TABLE_GLSL
#include "sfe_shared.glsl"
// The material table alone, with nothing only a fragment shader may use: vertex shaders include this.
// Shared with C++: renderModule/GpuMaterial.h is its home (renderModule/GpuShared.h).

// Material parameters, one entry per distinct material; the pass
// rules (dither cutoff, caster opacity, glass defaults) are resolved on the CPU when an entry is made.
struct SfeMaterial {
    float matRoughness SFE_INIT(0.5f);
    float matMetallic;
    float mapMask;
    float alphaCutoff;     // g-buffer: > 1 dithers
    float uvSel;
    float specFactor SFE_INIT(1.f);
    float clearcoat;
    float clearcoatRough SFE_INIT(0.04f);
    vec3 tint SFE_INIT(vec3(1.f));
    float opacity SFE_INIT(0.22f); // transparent: how much of what is behind it hides or, as glass, colours
    float ior SFE_INIT(1.52f); // glass
    float casterOpacity SFE_INIT(1.f); // shadow casters
    float shadowCutoff;    // shadow casters: < 0 takes the mask from r/g
    float albedoSlot;      // transparent: its albedo among the transparent surfaces' textures (sfeTransparentTexel), 0 none
    vec4 triplanarUv;      // u min, v min, u max, v max; see MaterialComponent::triplanar
    vec4 triplanarUv2;
    float triplanarRepeat; // repeats a metre, 0 for none
    float triplanarRepeat2;
    float triplanarRotated; // bit 1 the first layer's u and v swapped, bit 2 the second's
    float dissolve;         // 0..1, how much of a cut-out surface is gone: its pieces whose vPiece is under it;
                            // see MaterialComponent::dissolve
    float emissiveR;        // the light it gives off, times its emissive texture; floats, as a vec3 would move it
    float emissiveG;
    float emissiveB;
    float decalSet;         // which decals lie on it (sfe_decals.glsl), 0 for none; see MaterialComponent::decalSet
    vec4 user[2];           // the application's own, eight a material (MaterialComponent::user); never read here
    vec4 relief;            // its relief (MaterialComponent::relief): x depth in metres (0 none), y mid, z steps, w shade
    vec4 relief2;           // x how much light comes through it (MaterialComponent::translucency), y flags (1 parallax,
                            // 2 depth offset, 4 displaced, 8 inverted), z the tessellation's edge in pixels, w metres it reaches
    vec2 uvScale SFE_INIT(vec2(1.f)); // the first set's texture coordinates times this (MaterialComponent::uvScale)
    float skin;             // how much of it is skin, 0..1 (MaterialComponent::skin): the scatter under it (sfeUserSkin)
    float channels;         // which channel of its texture each map is read from: sfeChannel, sfeNormalTexel
    vec4 fur;               // its fur (MaterialComponent::fur): x length in metres (0 none), y shells, z density, w thickness
    vec4 fur2;              // x droop, y root shade, z metres it is drawn to; w not its fur's: metres thick the body
                            // it bounds is (MaterialComponent::thickness), 0 a thin sheet
    vec4 transparent;       // transparent: x how much of the light in it goes on through it (MaterialComponent::transmission);
                            // y normal map, z roughness, w transmission among the textures albedoSlot is in, 0 none
};

#ifndef SFE_SHARED_TYPES
layout(SFE_SET(0, 7), std430) readonly buffer SfeMaterials {
    SfeMaterial sfeMaterials[];
};

// Which channel of its texture each of a material's maps is read from (SfeMaterial::channels, SFE::MapChannels): two bits
// each from these, r 0 to a 3, packed by MaterialRules::gBufferChannels -- the slot's own unless the material names
// another, a picture packed with others (a ground's normal's x and y, roughness and occlusion in one).
const uint kSfeRoughnessChannel = 5u;   // green its own
const uint kSfeMetallicChannel = 7u;    // blue
const uint kSfeSpecularChannel = 9u;    // red, as the rest
const uint kSfeOcclusionChannel = 11u;
const uint kSfeHeightChannel = 13u;
const uint kSfeFurChannel = 15u;

// The value a map of one value has in `texel`, from the channel the material reads it from (kSfe...Channel).
float sfeChannel(float channels, vec4 texel, uint at) {
    return texel[(uint(channels + 0.5) >> at) & 3u];
}
// Its index, 0 red to 3 alpha.
int sfeChannelIndex(float channels, uint at) {
    return int((uint(channels + 0.5) >> at) & 3u);
}

// A normal map's texel as rgb, 0..1 each: as it is, or, where the material reads its x and y from two channels (bit 4;
// bits 0-1 and 2-3 which), with its z made again, the unit vector's out of the surface. A mip level's average of x and y
// is shorter than the normals it averages, but the z made from it is the unit vector's: the shortness that says the
// normals under a pixel disagree is in x and y alone there.
vec3 sfeNormalTexel(float channels, vec4 texel) {
    uint c = uint(channels + 0.5);
    if ((c & 16u) == 0u) {
        return texel.rgb;
    }
    vec2 xy = vec2(texel[c & 3u], texel[(c >> 2u) & 3u]) * 2.0 - 1.0;
    return vec3(xy, sqrt(max(0.0, 1.0 - dot(xy, xy)))) * 0.5 + 0.5;
}

#endif
#endif
