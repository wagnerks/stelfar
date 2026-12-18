#version 450 core
#include "sfe.glsl"
#include "sfe_debug_push.glsl"
layout(location = 0) out vec4 FragColor;

layout(location = 0) in vec3 texPos;

SFE_PUSH_BLOCK Push {
    SfeDebugLines pc;
};

void main()
{
    FragColor = pc.color;
}
