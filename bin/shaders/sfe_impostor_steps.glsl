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

// The bake's texels along a side a work group of the packing reads.
const uint kSfeImpostorPackTile = 64u;

// The packed frames: a frame's texels along its side at the place's finest level and in the bake; the levels; and the rows
// of blocks each of the three pictures is below the one before, its finest level's blocks along a side at the most.
struct SfeImpostorPack {
    uint frameTexels;
    uint bakeTexels;
    uint levels;
    uint apart;
};

#endif
