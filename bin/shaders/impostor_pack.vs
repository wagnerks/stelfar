#version 450 core
#include "sfe.glsl"
// One triangle over the whole target, no vertex buffer: impostor_pack.fs's every texel.
void main() {
    vec2 at = vec2(float((uint(SFE_VERTEX_ID) << 1u) & 2u), float(uint(SFE_VERTEX_ID) & 2u));
    gl_Position = vec4(at * 2.0 - 1.0, 0.0, 1.0);
}
