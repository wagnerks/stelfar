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

#include "sfe_waves.glsl"

void main() {
    vWorld = aWorld;
    // Raised and lowered by the wind's waves near the eye, where WaterPass draws the surface fine enough to carry them
    // (to waveNear.z metres, its waves no shorter than waveNear.w); past that it lies at its level and its slope alone
    // shows them.
    if (water.waveNear.z > water.waveNear.y) {
        float near = 1.0 - smoothstep(water.waveNear.y, water.waveNear.z, length(aWorld.xz - water.cameraPos.xz));
        if (near > 0.0) {
            float unused = 0.0;
            vWorld.y += near * (sfeWaveHeight(aWorld.xz, aFetch, water.sunColor.w, water.waveNear.w)
                + sfeWakes(aWorld.xz, water.sunColor.w, water.waveNear.w, vec2(0.0), vec2(0.0), unused).x);
        }
    }
    vFlow = aFlow;
    vFetch = aFetch;
    gl_Position = matrices.PV * vec4(vWorld, 1.0);
    SFE_SCENE_CLIP(gl_Position);
}
