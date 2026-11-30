#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_user_dissolve.glsl"
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in vec2 TexCoords1;
layout(location = 3) flat in uint vMaterial;
layout(location = 4) flat in float vPiece;

layout(SFE_SET(1, 4)) uniform sampler2D texture_diffuse1;

float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

void main() {
    SfeMaterial material = sfeMaterials[vMaterial];
    float cutoff = abs(material.shadowCutoff);
    // Read only for what is cut out; the second set of coordinates read again only where it is not the first's copy.
    if (cutoff > 0.0) {
        // The first set tiled as the surface tiles it (SfeMaterial::uvScale).
        // At the level of detail that fits a texel of the map, as the grass's shadow reads its atlas: a cut-out's levels
        // keep its coverage (TextureHandler::buildMipChain), and anything finer is more than a texel of the map can
        // show. Read at the finest, a coarse cascade's canopy fetched texels scattered over the whole of each leaf's sheet.
        vec4 t = texture(texture_diffuse1, TexCoords * material.uvScale);
        float a = material.shadowCutoff < 0.0 ? max(t.r, t.g) : t.a;
        // The second set's derivatives taken outside the choice, which a pixel of a quad may make otherwise than the one
        // beside it.
        const vec2 acrossX = dFdx(TexCoords1);
        const vec2 acrossY = dFdy(TexCoords1);
        a = min(a, TexCoords1 == TexCoords ? t.a : textureGrad(texture_diffuse1, TexCoords1, acrossX, acrossY).a);
        // A texel of a dissolving piece that does not stay (sfe_user_dissolve.glsl) casts no shadow either.
        if (a < cutoff || (vPiece < material.dissolve && !sfeUserDissolveKeeps(pow(t.rgb, vec3(2.2)) * material.tint))) {
            discard;
        }
    }
    float opacity = clamp(material.casterOpacity, 0.0, 1.0);
    if (opacity < 0.999 && ign(gl_FragCoord.xy) > opacity) {
        discard;
    }
}
