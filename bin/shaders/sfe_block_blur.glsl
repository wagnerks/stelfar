#ifndef SFE_BLOCK_BLUR_GLSL
#define SFE_BLOCK_BLUR_GLSL
#include "sfe_shared.glsl"
// What the blur of a 4x4 block's pattern (block_blur.cs, BlockBlur) is pushed.
// Shared with C++: renderModule/BlockBlur.h is its home (renderModule/GpuShared.h).

struct SfeBlockBlur {
    float tolPerMetre; // a tap counts for little past this many metres a metre from the eye off the centre's plane
    float tolBase;     // and this many more
    float skyValue;    // where nothing was drawn
    int scale SFE_INIT(1); // a texel of the input stands for the full-size pixel at this many times its place
};

#endif
