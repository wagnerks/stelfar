#version 450 core
#include "sfe.glsl"
#include "sfe_scatter.glsl"
// ScatterPass's map of the field, baked once as the field is taken: the application's (sfeUserScatterMap) at each
// texel, its rows along z.
layout(location = 0) in vec2 TexCoords;
layout(location = 0) out vec4 FragColor;

#include "sfe_user_scatter_map.glsl"

void main() {
    FragColor = clamp(sfeUserScatterMap((TexCoords - 0.5) * scatter.field.w), 0.0, 1.0);
}
