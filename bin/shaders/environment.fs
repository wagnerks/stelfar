#version 450 core
#include "sfe.glsl"
#include "sfe_sky.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;
layout(SFE_SET(0, 20)) uniform sampler2D radiance;
layout(SFE_SET(0, 15), std140) uniform EnvironmentBlock {
    SFE_SKY_PARAMS
} env;

void main() {
    vec4 ray = env.invViewProj * vec4(vNdc, 0.5, 1.0);
    FragColor = vec4(sfeSkyRadiance(radiance, ray.xyz / ray.w) * env.cameraPos.w, 1.0);
}
