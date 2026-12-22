#version 450 core
#include "sfe.glsl"

// A triangle by its vertex number alone, no vertex buffer: numbers 0-2 the left half's in red, 3-5 the right half's in
// green, any other off the target. A draw from its first vertex 3 lands on the right, as Vulkan's gl_VertexIndex counts
// from a draw's first vertex.
layout(location = 0) flat out vec4 vColor;

void main() {
    const vec2 corners[6] = vec2[6](vec2(-1.0, -3.0), vec2(-1.0, 3.0), vec2(0.0, 0.0), vec2(1.0, -3.0), vec2(1.0, 3.0), vec2(0.0, 0.0));
    uint n = uint(SFE_VERTEX_ID);
    gl_Position = n < 6u ? vec4(corners[n], 0.5, 1.0) : vec4(4.0, 4.0, 0.5, 1.0);
    vColor = n < 3u ? vec4(1.0, 0.0, 0.0, 1.0) : vec4(0.0, 1.0, 0.0, 1.0);
}
