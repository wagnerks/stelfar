#ifndef SFE_LIMB_RECORD_GLSL
#define SFE_LIMB_RECORD_GLSL
#include "sfe_shared.glsl"
// A limb of a plant as its model's .limbs file and the limbs' buffer hold it (renderModule/Limbs.h, sfe_wind.glsl's
// sfeLimbs): every model's limbs back to back. The first record holds what they all are moved by (Params group Wind):
// pivot x their lean, y their pace, z the leaves' flutter, holder their swing; axis x the metres a second of a full wind,
// y the pixels of motion left unseen (sfeWindLimbsSpeed).
// Shared with C++: renderModule/Limbs.h is its home (renderModule/GpuShared.h).

struct SfeLimb {
    vec3 pivot;           // where it hangs from, in the model's own axes and metres
    float holder SFE_INIT(-1.f); // what it hangs on: in the file its index there, -1 for none; in the buffer its place, 0 for none
    vec3 axis;            // its pivot to its tip
    float lean;           // radians its tip leans in a wind of kSfeLimbWindRef bent a little (sfe_limbs.glsl)
    float hz;             // its own beat
    float flutter;        // radians a sprig turns about its stalk in that wind; 0 for wood
    float phase;          // 0..1, its own
    float flutterHz;
    float bend SFE_INIT(2.f); // the power its sag goes as along it, u^bend (sfeLimbShare)
    float sums[3];        // how fast its holders turn its points: sfeLimbHeldSpeedMost's (Limbs::speedSums; the file's are not read)
};

#endif
