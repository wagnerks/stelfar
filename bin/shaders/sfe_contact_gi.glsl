#ifndef SFE_CONTACT_GI_GLSL
#define SFE_CONTACT_GI_GLSL
#include "sfe_shared.glsl"
// What the contact shadows and the near bounce (contact_gi.fs, ContactGIPass) are given.
// Shared with C++: renderModule/renderPasses/ContactGIPass.h is its home (renderModule/GpuShared.h).

struct SfeContactGiBlock {
    vec3 lightDir SFE_INIT(vec3(0.f, -1.f, 0.f));
    float contactStrength SFE_INIT(0.9f);
    vec3 lightColor SFE_INIT(vec3(1.f, 0.96f, 0.88f));
    float giStrength SFE_INIT(0.5f);
    vec3 viewPos;
    float maxDistance SFE_INIT(1.35f);
    vec2 resolution SFE_INIT(vec2(1.f));
    float thickness SFE_INIT(0.08f);
    float giRadius SFE_INIT(0.55f);
};

#endif
