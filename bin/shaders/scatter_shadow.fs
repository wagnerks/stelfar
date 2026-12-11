#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
// A thing ScatterPass draws, into a shadow map: only where its colour's alpha is solid.
layout(location = 2) in vec2 vUv;
layout(location = 6) flat in uint vShape;

layout(SFE_SET(0, 9), std430) readonly buffer ScatterShapes {
    SfeScatterShape shapes[];
};
SFE_SCATTER_TEXTURES

void main() {
    if (texture(scatterTextures[shapes[vShape].textures.x], vUv).a < 0.5) {
        discard;
    }
}
