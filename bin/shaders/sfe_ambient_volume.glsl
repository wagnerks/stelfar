#ifndef SFE_AMBIENT_VOLUME_GLSL
#define SFE_AMBIENT_VOLUME_GLSL
#include "sfe_shared.glsl"
// A shelter's enclosure as the lighting reads it (AmbientVolumes, RenderData::ambient): six inward half-spaces in its
// local space, and x what of the sky's light it lets through, y the width it fades in over.
// Shared with C++: renderModule/AmbientVolumes.h is its home (renderModule/GpuShared.h).

const int kSfeAmbientVolumes = 4;

struct SfeAmbientVolume {
    mat4 toLocal SFE_INIT(mat4(1.f));
    vec4 planes[6];
    vec4 attenuation SFE_INIT(vec4(1.f, 0.01f, 0.f, 0.f)); // transmission, fade width
};

#endif
