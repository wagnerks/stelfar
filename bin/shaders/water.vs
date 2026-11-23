#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
#include "sfe_water.glsl"
layout(location = 0) in vec3 aWorld;
layout(location = 1) in vec2 aFlow;
layout(location = 2) in float aFetch; // metres of open water the wind runs over to here (WaterSurface::Vertex)

layout(location = 0) out vec3 vWorld;
layout(location = 1) out vec2 vFlow;
layout(location = 2) out float vFetch;

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SFE_SHARED_MATRICES
} matrices;

layout(SFE_SET(0, 15), std140) uniform WaterBlock {
    SFE_WATER_PARAMS
} water;

void main() {
    vWorld = aWorld;
    vFlow = aFlow;
    vFetch = aFetch;
    gl_Position = matrices.PV * vec4(vWorld, 1.0);
    SFE_SCENE_CLIP(gl_Position);
}
