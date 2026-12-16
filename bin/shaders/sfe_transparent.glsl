#ifndef SFE_TRANSPARENT_GLSL
#define SFE_TRANSPARENT_GLSL
#include "sfe_shared.glsl"
// What TransparentPass gives the fragment shader of a transparent surface -- glass.fs, or a material's own: what g_buffer.vs
// hands on, the lit scene behind (sceneCopy), the sky's reflections, the sun (params) and the material table. The
// colour is blended over what is behind premultiplied: its alpha already multiplied in. Include after sfe.glsl and
// sfe_material.glsl.
// Shared with C++: renderModule/renderPasses/TransparentPass.h is its home (renderModule/GpuShared.h).

// The eye, the picture's size, the glass's roughness and the sun (its PushConstants block).
struct SfeTransparentBlock {
    vec3 viewPos;
    float pad2;
    vec2 resolution SFE_INIT(vec2(1.f));
    float pad3;
    float roughness SFE_INIT(0.05f);
    vec3 lightDir SFE_INIT(vec3(0.f, -1.f, 0.f));
    float pad0;
    vec3 lightColor SFE_INIT(vec3(1.f));
    float pad1;
};

#ifndef SFE_SHARED_TYPES
layout(location = 0) in vec3 FragPos;
layout(location = 1) in vec2 TexCoords;
layout(location = 2) in mat3 TBN;
layout(location = 5) in vec2 TexCoords1;
layout(location = 6) flat in uint vMaterial;

layout(location = 0) out vec4 FragColor;

#include "sfe_transmission.glsl"
layout(SFE_SET(0, 13)) uniform samplerCube prefilterMap;
// Every transparent albedo in one array; each glass draw holds one instance, so the index is constant per draw.
layout(SFE_SET(0, 16)) uniform sampler2D albedoMaps[8];

layout(SFE_SET(0, 5), std140) uniform SharedMatrices {
    SfeRenderMatrices matrices;
};

layout(SFE_SET(0, 15), std140) uniform PushConstants {
    SfeTransparentBlock params;
};

#endif
#endif
