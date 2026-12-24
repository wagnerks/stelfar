#version 450 core
#include "sfe.glsl"
// rhi_test_vertex.vs with the draw's instance read, firstInstance in it: the copy's own red, a twentieth a number.
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec4 aColor;

layout(location = 0) out vec4 vColor;

void main() {
    gl_Position = vec4(aPos, 0.0, 1.0);
    vColor = vec4(float(SFE_INSTANCE_ID) / 20.0, aColor.gba);
}
