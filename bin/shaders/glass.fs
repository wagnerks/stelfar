#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_transparent.glsl"
#include "sfe_pbr.glsl"
// What an application lays on the glass (sfe_user_glass.glsl; the engine's defaults lay nothing).
#include "sfe_user_glass.glsl"

// How far a body of glass throws what is seen through it, metres: about its own thickness, of a thing held in a hand or
// two. What stands nearer behind it is bent by no more than the way to it.
const float kBodyReach = 0.25;
// How much more blue is bent than green, and green than red.
const float kDispersion = 0.03;

// A transparent surface (MaterialComponent::transparent): as much glass as its material's transmission and that map say,
// the rest of it a surface lit as any other and laid over what is behind by its opacity. Glass is a wall that filters what
// is behind it, whatever that is, other glass too, and mirrors what is round it; a body of it (MaterialComponent::thick)
// bends the opaque picture behind as well. A clear coat (MaterialComponent::clearcoat) lies over either, smooth over its
// bumps, and mirrors by a roughness of its own.

// What a wall mirrors of the light: at the side it comes in by and, of what goes on, at the side it leaves by, back and
// forth between them. A body mirrors by the first alone, its other side being a surface of its own.
vec3 wallMirrors(vec3 F) {
    return 2.0 * F / (vec3(1.0) + F);
}

void main() {
    if (sfeOtherSide() || sfeNearFaded(gl_FragCoord)) {
        discard;
    }
    SfeMaterial material = sfeMaterials[vMaterial];
    vec3 V = normalize(params.viewPos - FragPos);
    float shortened;
    vec3 coatN;
    vec3 N = sfeTransparentNormal(V, shortened, coatN);
    float NdotV = clamp(dot(N, V), 0.0, 1.0);

    vec4 albedoTexel = sfeTransparentTexel(material.albedoSlot, 1u);
    vec3 albedo = material.tint * pow(max(albedoTexel.rgb, vec3(0.0)), vec3(2.2));
    // Its roughness and its metal, each times what its picture says of it: one picture for both, as glTF packs them.
    float roughness = material.matRoughness;
    float metallic = material.matMetallic;
    if (material.transparent.z > 0.5) {
        vec4 texel = sfeTransparentTexel(material.transparent.z, 8u);
        roughness *= sfeChannel(material.channels, texel, kSfeRoughnessChannel);
        metallic *= (uint(material.mapMask + 0.5) & 2u) != 0u ? sfeChannel(material.channels, texel, kSfeMetallicChannel) : 1.0;
    }
    // No smoother than the picture says glass is, and as rough as the normals inside the pixel spread its highlight.
    roughness = sfeFilteredRoughness(N, clamp(max(roughness, params.roughness), 0.045, 1.0), shortened);
    float transmission = material.transparent.x * sfeTransparentTexel(material.transparent.w, 256u).r * (1.0 - metallic);
    bool body = (uint(material.mapMask + 0.5) & 256u) != 0u;
    float walled = body ? 0.0 : transmission;

    // What it mirrors: the environment, and the sun as the rest of the scene mirrors it.
    float ior = max(material.ior, 1.02);
    float f0 = pow((ior - 1.0) / (ior + 1.0), 2.0);
    vec3 F0 = mix(vec3(f0), albedo, metallic);
    // Under a coat light comes to it out of the coat, not out of air, and glass there meets nearly its own index: it mirrors
    // next to nothing, and what a coated glass shows is the coat's (as Filament has it, for a coat of index 1.5).
    vec3 root = sqrt(F0);
    vec3 coated = (vec3(1.0) - 5.0 * root) / (vec3(5.0) - root);
    F0 = mix(F0, coated * coated, material.clearcoat);
    vec3 F = fresnelSchlickRoughness(NdotV, F0, roughness);
    F = mix(F, wallMirrors(F), walled);
    vec3 mirrored = textureLod(prefilterMap, reflect(-V, N), roughness * MAX_REFLECTION_LOD).rgb * F;
    vec3 L = dot(params.lightDir, params.lightDir) > 1e-4 ? normalize(-params.lightDir) : vec3(0.0, 1.0, 0.0);
    vec3 sunCol = params.lightColor * PI; // as deferred_shading.fs takes it
    float nDotL = max(dot(N, L), 0.0);
    vec3 glint = nDotL > 0.0 ? cookTorrance(N, V, L, vec3(0.0), F0, roughness, 0.0, sunCol, 1.0) : vec3(0.0);
    vec3 coatMirrors = vec3(0.0);
    if (material.clearcoat > 0.0) {
        float coatRoughness = sfeFilteredRoughness(coatN, clamp(material.clearcoatRough, 0.045, 1.0), 1.0);
        vec3 Fc = fresnelSchlickRoughness(clamp(dot(coatN, V), 0.0, 1.0), vec3(0.04), coatRoughness);
        coatMirrors = mix(Fc, wallMirrors(Fc), walled) * material.clearcoat;
        vec3 under = vec3(1.0) - coatMirrors;
        mirrored = mirrored * under
            + textureLod(prefilterMap, reflect(-V, coatN), coatRoughness * MAX_REFLECTION_LOD).rgb * coatMirrors;
        glint *= under;
        if (dot(coatN, L) > 0.0) {
            glint += cookTorrance(coatN, V, L, vec3(0.0), vec3(0.04), max(coatRoughness, 0.08), 0.0, sunCol, 1.0) * material.clearcoat;
        }
    }

    // As a surface: what light falls on it, scattered (deferred_shading.fs's irradiance is pi times the mean radiance).
    float topLevel = float(textureQueryLevels(prefilterMap) - 1);
    vec3 scattered = albedo * (textureLod(prefilterMap, N, topLevel).rgb * PI + sunCol * nDotL / PI)
        * (vec3(1.0) - F) * (1.0 - metallic) * (vec3(1.0) - coatMirrors);
    float covers = clamp(material.opacity * albedoTexel.a, 0.0, 1.0);

    // As glass: what it lets through, filtered by its colour as far as its opacity says: glTF's thin wall, of whose light a
    // share as large as the alpha comes out times the colour, the rest as it was.
    vec3 through = mix(vec3(1.0), clamp(albedo, vec3(0.0), vec3(1.0)), covers) * (vec3(1.0) - F) * (vec3(1.0) - coatMirrors);
    vec2 straight = gl_FragCoord.xy / params.resolution;
    vec3 behind;
    if (body) {
        float path;
        vec2 bent = sfeSeenThrough(refract(-V, N, 1.0 / ior), kBodyReach, path) - straight;
        behind = vec3(texture(sceneCopy, straight + bent * (1.0 - kDispersion)).r, texture(sceneCopy, straight + bent).g,
            texture(sceneCopy, straight + bent * (1.0 + kDispersion)).b);
    } else {
        behind = textureLod(sceneCopy, straight, 0.0).rgb;
    }
    // What the application lays on the glass (sfe_user_glass.glsl): it may change what shows through; x how clouded the
    // glass is, y how much of it is hidden under `over`, a colour already lit.
    vec3 shown = behind * through;
    vec3 over;
    vec2 laid = sfeUserGlass(N, params.lightColor, nDotL, shown, over);
    // A wall lets the picture itself through, everything drawn behind it so far: the blend dims it by the least any of its
    // colours is let through by, and what the others are let through by more is added from the opaque picture. A body, or
    // a clouded wall, puts what is behind it in itself.
    float least = min(through.r, min(through.g, through.b));
    float own = body ? 1.0 : clamp(laid.x, 0.0, 1.0);
    vec3 glass = mix(behind * (through - vec3(least)), shown, own);
    float glassCovers = mix(1.0 - least, 1.0, own);

    vec3 color = mix((scattered + mirrored + glint) * covers, glass + mirrored + glint * (1.0 - laid.y), transmission);
    float alpha = mix(covers, glassCovers, transmission);
    FragColor = vec4(max(mix(color, over, laid.y), vec3(0.0)), mix(alpha, 1.0, laid.y));
}
