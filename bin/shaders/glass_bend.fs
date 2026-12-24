#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_transparent.glsl"

// How far aside a body of glass (MaterialComponent::thickness) throws the eye's ray here, in shares of the picture: the ray
// refracted at its surface and followed as far as the body is thick, or to the opaque thing in it. TransparentPass adds
// up every layer's over a pixel, and glass_bent.fs puts the picture behind through the sum. A wall of glass, and what of a
// material is no glass, throw it nowhere.
void main() {
    if (sfeOtherSide() || sfeNearFaded(gl_FragCoord)) {
        discard;
    }
    SfeMaterial material = sfeMaterials[vMaterial];
    float thickness = material.fur2.w;
    float glass = sfeTransmission(material, sfeTransparentRoughMetal(material).y);
    if (thickness <= 0.0 || glass <= 0.0) {
        discard;
    }
    vec3 V = normalize(params.viewPos - FragPos);
    float shortened;
    vec3 unbumped;
    vec3 N = sfeTransparentNormal(V, shortened, unbumped);
    float path;
    vec2 bent = sfeSeenThrough(refract(-V, N, 1.0 / max(material.ior, 1.0)), thickness, path);
    FragColor = vec4((bent - gl_FragCoord.xy / params.resolution) * glass, 0.0, 0.0);
}
