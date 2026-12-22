#ifndef SFE_PIXEL_COST_GLSL
#define SFE_PIXEL_COST_GLSL
#include "sfe_shared.glsl"
// What the pixel cost view's steps are pushed (PixelCostPass): the clear of a region (pixel_cost_clear.cs), and the view
// of all of them (pixel_cost_view.fs).
// Shared with C++: renderModule/renderPasses/PixelCostPass.h is its home (renderModule/GpuShared.h).

// A region's clear.
struct SfePixelCostClear {
    uint offset; // the region's first word
    uint width;
    uint height;
    uint count;  // its words, its head's four among them
};

// The view's scale and the regions.
struct SfePixelCostView {
    float least SFE_INIT(1000.f);    // the cycles at the scale's foot
    float most SFE_INIT(1000000.f);     // and at its head
    vec2 costSize SFE_INIT(vec2(1.f));  // the first region's: the size the scene is drawn at
    vec2 viewSize SFE_INIT(vec2(1.f));  // this picture's, the resolved one
    int levels;     // the regions of the render size and its halves, five
    float pad;
    uvec4 offsets;  // the first four's first words
    uint offset4;   // the fifth's
    uint pad1;
    uint pad2;
    uint pad3;
};

#endif
