#version 450 core
#include "sfe.glsl"
#include "sfe_material.glsl"
#include "sfe_user_dissolve.glsl"
#include "sfe_caster_cutout.glsl"
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in vec2 TexCoords1;
layout(location = 3) flat in uint vMaterial;
layout(location = 4) flat in float vPiece;
layout(location = 5) in vec2 vAcross;

layout(SFE_SET(1, 4)) uniform sampler2D texture_diffuse1;

#include "sfe_cascade_push.glsl"

void main() {
    SfeMaterial material = sfeMaterials[vMaterial];
    if (sfeCasterCutOut(material, texture_diffuse1, TexCoords, TexCoords1, vPiece)) {
        discard;
    }
    if (sfeLightHole(material.mapMask, vAcross, params.thinLight)) {
        discard;
    }
    float opacity = clamp(material.casterOpacity, 0.0, 1.0);
    if (opacity < 0.999 && sfeInterleavedGradientNoise(gl_FragCoord.xy, 0u) > opacity) {
        discard;
    }
}
