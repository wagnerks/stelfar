#version 450 core
#include "sfe.glsl"
#include "sfe_environment.glsl"
layout(location = 0) in vec2 vNdc;
layout(location = 0) out vec4 FragColor;
layout(SFE_SET(0, 20)) uniform sampler2D environment;
layout(SFE_SET(0, 15), std140) uniform EnvironmentBlock {
    SFE_LIGHT_PARAMS
    vec4 gain; // x the settings' gain on the environment
} env;

// The environment where nothing is drawn.
void main() {
    vec4 ray = env.invViewProj * vec4(vNdc, 0.5, 1.0);
    FragColor = vec4(sfeEnvironment(environment, normalize(ray.xyz / ray.w)) * env.gain.x, 1.0);
}
