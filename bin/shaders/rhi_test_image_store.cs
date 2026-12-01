#version 450 core
#include "sfe.glsl"

// Writes each texel of the level it is given its own coordinates (x * 30 + 5, y * 30 + 5, 200, 255), so a write to
// the wrong texel or the wrong level reads back as another colour. Four by four a group; past the level's size, nothing.
layout(local_size_x = 4, local_size_y = 4) in;

layout(SFE_SET(0, 0), rgba8) uniform writeonly image2D target;

void main() {
    const ivec2 at = ivec2(gl_GlobalInvocationID.xy);
    if (any(greaterThanEqual(at, imageSize(target)))) {
        return;
    }
    imageStore(target, at, vec4(float(at.x * 30 + 5), float(at.y * 30 + 5), 200.0, 255.0) / 255.0);
}
