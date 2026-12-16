#ifndef SFE_GPU_SCENE_STEPS_GLSL
#define SFE_GPU_SCENE_STEPS_GLSL
#include "sfe_shared.glsl"
// What GpuScene hands its compute passes each step, as push constants: the depth pyramid's (hiz.cs), the glass's sort
// (gpu_glass.cs) and the streaming's measure of a list (gpu_need.cs).
// Shared with C++: GpuScene.cpp is its home (renderModule/GpuShared.h).

// One level of the depth pyramid made from the one below (or the depth texture).
struct SfeHizStep {
    uint srcOffset;
    uint srcWidth;
    uint srcHeight;
    uint dstOffset;
    uint dstWidth;
    uint dstHeight;
    uint fromTexture; // 0 the level below, 1 depthTexture, 2 one layer of depthArray
    uint layer;
};

// A stage of the glass's sort, and the way the camera looks.
struct SfeGlassStep {
    uint stage;
    uint count;       // real instances
    uint paddedCount; // power of two, the sort's range
    uint j;
    uint k;
    uint base;        // first instance slot of the glass batch
    uint pad0;
    uint pad1;
    vec4 forward;     // xyz the way the camera looks; its place is the view's lodOrigin
};

// One list's measure of what its copies ask the streaming for.
struct SfeNeedStep {
    vec4 eye;            // xyz the player's camera, w the pixels a metre covers a metre away (the textures')
    uint batchCount;
    uint words;          // need's, all of them
    uint pass;           // 0 need emptied, 1 measured into
    float nearest;       // the least distance counted for the textures, metres
    float lead;          // metres taken off every distance: how near the camera may come before what is read for it is in
    uint seenKnown;      // 1: seenLast says which of this list's copies were seen; 0: every copy counts as seen; 2: none does
    uint materialWords;  // the materials' words this list measures: 0 none
    uint meshBase;       // where the meshes' words start
    uint meshWords;      // and how many there are: 0 none measured
    float pixelsPerUnit; // the pixels a unit of radius covers a unit away (sfeLodPixelsPerUnit, the camera's)
    // The pixels this list's copies count as, of the camera's: a shadow view's, whose levels are coarser; under 0, a list
    // drawn at the full level whatever the size (glass).
    float levelScale SFE_INIT(1.f);
    // The copy the dense patch is drawn over, and the patch's square (xy its least corner, z its side; 0 none): where that
    // copy reaches into it, it asks for its full level, as the cull draws it (sfePatchHostWhole), the G-buffer's alone.
    uint patchHost SFE_INIT(0xFFFFFFFFu);
    vec4 patchSquare;
    uint patchPad;
    uint pad0;
    uint pad1;
    uint pad2;
};
#endif
