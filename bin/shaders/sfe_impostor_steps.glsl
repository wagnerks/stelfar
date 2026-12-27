#ifndef SFE_IMPOSTOR_STEPS_GLSL
#define SFE_IMPOSTOR_STEPS_GLSL
#include "sfe_shared.glsl"
// What SceneImpostors pushes the passes that make an impostor: each part's bake draw (impostor_bake.vs and .fs), the
// measure of what the frames made stray by (impostor_measure.cs), and the packing of the frames (impostor_pack.cs).
// Shared with C++: SceneImpostors.cpp is its home (renderModule/GpuShared.h).

// A part's bake: the sphere its frames are pictures of, and what it draws.
struct SfeImpostorBake {
    vec4 sphere;
    uint flags;
    uint material;
    uint part;
    uint pad;
};

// The frames measured, from the first.
struct SfeImpostorMeasure {
    uint first;
    uint flags;
    uint pad0;
    uint pad1;
};

// A level of the packed frames: a frame's texels along its side at it and in the bake; where its first block goes in the
// blocks packed (x, and y above 16 bits); and how many rows of them each of the three pictures is below the one before.
struct SfeImpostorPack {
    uint frameTexels;
    uint bakeTexels;
    uint first;
    uint apart;
};

#endif
