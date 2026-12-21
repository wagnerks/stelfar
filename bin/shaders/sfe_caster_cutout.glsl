#ifndef SFE_CASTER_CUTOUT_GLSL
#define SFE_CASTER_CUTOUT_GLSL
// Whether a cut-out caster lets the light through at a texel of a shadow map, whichever light's: the sun's cascades and
// the sky's cover (cascadeShadowMap.fs), a point light's faces (pointLightMap.fs). One text for both, so a leaf casts the
// same shadow by a fire as by the sun. Included after sfe_material.glsl and sfe_user_dissolve.glsl.
//
// `mask`: what the caster is cut by, read on `uv`, its first set of coordinates; on `uv1`, the second, too only where the
// g-buffer reads its cut-out there (sfe_gbuffer_masked.glsl: the colour on the first set, its normal or specular on the
// second). (Read there wherever the two sets differed, a leaf card whose second set is a point on its occlusion strip
// cast a shadow by whatever of its sheet lay at that one point: most of a tree's leaves none.) `piece`: the caster's
// piece's key (sfePieceKey).
bool sfeCasterCutOut(SfeMaterial material, sampler2D mask, vec2 uv, vec2 uv1, float piece) {
    float cutoff = abs(material.shadowCutoff);
    if (cutoff <= 0.0) {
        return false;
    }
    // The first set tiled as the surface tiles it (SfeMaterial::uvScale).
    // At the level of detail that fits a texel of the map, as the grass's shadow reads its atlas: a cut-out's levels
    // keep its coverage (TextureHandler::buildMipChain), and anything finer is more than a texel of the map can
    // show. Read at the finest, a coarse cascade's canopy fetched texels scattered over the whole of each leaf's sheet.
    vec4 t = texture(mask, uv * material.uvScale);
    float a = material.shadowCutoff < 0.0 ? max(t.r, t.g) : t.a;
    uint uvBits = uint(material.uvSel + 0.5);
    if ((uvBits & 1u) == 0u && (uvBits & 6u) != 0u) {
        a = min(a, texture(mask, uv1).a);
    }
    // A texel of a dissolving piece that does not stay (sfe_user_dissolve.glsl) casts no shadow either.
    return a < cutoff || (piece < material.dissolve && !sfeUserDissolveKeeps(pow(t.rgb, vec3(2.2)) * material.tint));
}
#endif
