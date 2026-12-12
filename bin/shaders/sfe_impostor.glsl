#ifndef SFE_IMPOSTOR_GLSL
#define SFE_IMPOSTOR_GLSL
// A shape's impostor (renderModule/SceneImpostors.h): pictures of it from kSfeImpostorFrames x kSfeImpostorFrames ways round
// it, each a frame of the impostor's layer, and how a view takes them -- which way each frame looks, the three a direction
// falls between and by how much of each, how far the picture strays from the shape. One text for the GPU (the bake,
// impostor_bake.vs; the draw, impostor.vs and impostor.fs; the walk, scene_copies.cs) and for C++ (renderModule/ImpostorRule.h),
// whose tests hold the two to each other. Written in what GLSL and C++ share, as sfe_voxel.glsl: scalars, uint, bool,
// f-suffixed literals, no vectors and no includes; every function SFE_IMPOSTOR_FN, which C++ makes inline, and every
// result given back through a parameter SFE_IMPOSTOR_OUT_FLOAT or SFE_IMPOSTOR_OUT_UINT, which C++ makes a reference.
//
// The ways are the octahedron's (a direction's parts over the sum of their sizes, its lower half folded out over the
// corners): over the whole sphere for a shape whose copies lie any way up, or -- hemi, for one whose copies all stand
// upright -- over its upper half alone, turned a quarter so that the square holds it whole, twice as finely. A frame sits at
// each corner of the grid's cells, so a direction falls in one cell, between the three frames of the half of it it is in.
#ifndef SFE_IMPOSTOR_FN
#define SFE_IMPOSTOR_FN
#endif
#ifndef SFE_IMPOSTOR_OUT_FLOAT
#define SFE_IMPOSTOR_OUT_FLOAT out float
#define SFE_IMPOSTOR_OUT_UINT out uint
#endif

// Frames along each side of the grid, and a frame's texels along each side at their finest: a whole layer's. An impostor
// strays by a texel of its frames and by what its frames' ways apart leave between them (what it is measured to stray by),
// so the layer's texels go to as many frames as keeps the two alike: drawn as impostor.fs draws them and measured as
// SceneImpostors measures them, a box's impostor strays by 0.17-0.29 of its radius on 8 x 8 frames of 64 texels (a texel
// 0.03), by 0.10-0.16 on 16 x 16 of 32 (a texel 0.06), by a texel of 0.125 on 32 x 32 of 16; an upright post's by 0.11,
// 0.06 and 0.125.
const uint kSfeImpostorFrames = 16u;
const uint kSfeImpostorTexels = 32u;
// The levels of a whole layer: its finest and three coarser, each half the last, down to 4 texels a frame.
const uint kSfeImpostorLevels = 4u;
// The sizes of a shape's place in the atlas: a whole layer (0), a quarter of one (1) or a sixteenth (2), each its frames
// half as fine as the last and a level fewer -- a shape drawn only far off has a small place. A place is a block of the
// layer's 4 x 4 cells, 4 >> size along each side, at a cell of its own size's grid (sfeImpostorPlace).
const uint kSfeImpostorSizes = 3u;
// The words a shape has in a walk's feedback for its copies (sfe_scene_walk.glsl): how many wanted it by the coarsest size
// of place that shows them within the threshold, then (the views of the picture) by the coarsest whose texel is no wider
// than a pixel of the picture.
const uint kSfeImpostorCounts = 2u * kSfeImpostorSizes;
const uint kSfeImpostorCells = 4u;
// A shape's impostor kind (SceneImpostors' record's flags): its frames over the upper half of the sphere.
const uint kSfeImpostorHemi = 1u;

SFE_IMPOSTOR_FN float sfeImpostorSign(float v) {
    return v < 0.0f ? -1.0f : 1.0f;
}

// The grid's place (u, v, each 0..1 over the grid) a direction (dx, dy, dz, from the shape towards the eye, in its own
// axes, any length) falls at. A hemi impostor's below the horizon is taken as the horizon's.
SFE_IMPOSTOR_FN void sfeImpostorEncode(float dx, float dy, float dz, bool hemi, SFE_IMPOSTOR_OUT_FLOAT u, SFE_IMPOSTOR_OUT_FLOAT v) {
    if (hemi) {
        dy = dy > 0.0f ? dy : 0.0f;
    }
    float sum = abs(dx) + abs(dy) + abs(dz);
    if (sum <= 0.0f) {
        u = 0.5f;
        v = 0.5f;
        return;
    }
    float px = dx / sum;
    float pz = dz / sum;
    float x = px;
    float y = pz;
    if (hemi) {
        x = px + pz;
        y = px - pz;
    }
    else if (dy < 0.0f) {
        x = (1.0f - abs(pz)) * sfeImpostorSign(px);
        y = (1.0f - abs(px)) * sfeImpostorSign(pz);
    }
    u = x * 0.5f + 0.5f;
    v = y * 0.5f + 0.5f;
}

// The unit direction at a grid's place (u, v): sfeImpostorEncode's back.
SFE_IMPOSTOR_FN void sfeImpostorDecode(float u, float v, bool hemi, SFE_IMPOSTOR_OUT_FLOAT dx, SFE_IMPOSTOR_OUT_FLOAT dy,
                                       SFE_IMPOSTOR_OUT_FLOAT dz) {
    float x = u * 2.0f - 1.0f;
    float y = v * 2.0f - 1.0f;
    float px = x;
    float pz = y;
    if (hemi) {
        px = (x + y) * 0.5f;
        pz = (x - y) * 0.5f;
    }
    float py = 1.0f - abs(px) - abs(pz);
    if (py < 0.0f) {
        float fx = (1.0f - abs(pz)) * sfeImpostorSign(px);
        float fz = (1.0f - abs(px)) * sfeImpostorSign(pz);
        px = fx;
        pz = fz;
    }
    float size = sqrt(px * px + py * py + pz * pz);
    dx = px / size;
    dy = py / size;
    dz = pz / size;
}

// Frame (i, j)'s place on the grid: its corner of the cells.
SFE_IMPOSTOR_FN float sfeImpostorFramePlace(uint i) {
    return float(i) / float(kSfeImpostorFrames - 1u);
}

// The three frames a grid's place falls between (each i + j * kSfeImpostorFrames) and how much of each (summing to 1): the
// half of its cell it is in, split along the cell's diagonal from its low corner to its high.
SFE_IMPOSTOR_FN void sfeImpostorFramesAt(float u, float v, SFE_IMPOSTOR_OUT_UINT f0, SFE_IMPOSTOR_OUT_UINT f1, SFE_IMPOSTOR_OUT_UINT f2,
                                         SFE_IMPOSTOR_OUT_FLOAT w0, SFE_IMPOSTOR_OUT_FLOAT w1, SFE_IMPOSTOR_OUT_FLOAT w2) {
    float last = float(kSfeImpostorFrames - 1u);
    float gx = min(max(u, 0.0f), 1.0f) * last;
    float gy = min(max(v, 0.0f), 1.0f) * last;
    float cx = min(floor(gx), last - 1.0f);
    float cy = min(floor(gy), last - 1.0f);
    float fx = gx - cx;
    float fy = gy - cy;
    uint i = uint(cx);
    uint j = uint(cy);
    uint n = kSfeImpostorFrames;
    // The cell's corners: low (i, j), high (i + 1, j + 1), and the one of the half it is in.
    f0 = i + j * n;
    f2 = (i + 1u) + (j + 1u) * n;
    if (fx >= fy) {
        f1 = (i + 1u) + j * n;
        w0 = 1.0f - fx;
        w1 = fx - fy;
        w2 = fy;
    }
    else {
        f1 = i + (j + 1u) * n;
        w0 = 1.0f - fy;
        w1 = fy - fx;
        w2 = fx;
    }
}

// The way a frame looks along (dx, dy, dz: from the shape towards its eye, unit) and its picture's axes across it: right
// (rx, ry, rz) and up (ux, uy, uz), right x up the way to its eye. Up is the shape's up as it shows from there, or its z
// looking straight up or down.
SFE_IMPOSTOR_FN void sfeImpostorAxes(float dx, float dy, float dz, SFE_IMPOSTOR_OUT_FLOAT rx, SFE_IMPOSTOR_OUT_FLOAT ry,
                                     SFE_IMPOSTOR_OUT_FLOAT rz, SFE_IMPOSTOR_OUT_FLOAT ux, SFE_IMPOSTOR_OUT_FLOAT uy,
                                     SFE_IMPOSTOR_OUT_FLOAT uz) {
    float ax = 0.0f;
    float ay = 1.0f;
    float az = 0.0f;
    if (abs(dy) > 0.999f) {
        ay = 0.0f;
        az = 1.0f;
    }
    // right = a x d, up = d x right.
    rx = ay * dz - az * dy;
    ry = az * dx - ax * dz;
    rz = ax * dy - ay * dx;
    float size = sqrt(rx * rx + ry * ry + rz * rz);
    rx = rx / size;
    ry = ry / size;
    rz = rz / size;
    ux = dy * rz - dz * ry;
    uy = dz * rx - dx * rz;
    uz = dx * ry - dy * rx;
}

// The ways an impostor is measured from against its shape's triangles (SceneImpostors' measure, impostor_measure.cs): the
// middle of each of the grid's cells, half way along its diagonal, between the frames at its low corner and its high by
// half each -- on the grid the furthest of the cell's ways from the frames it is drawn from, and over the sphere no way
// lies further from the frames it is drawn from, each by its weight, than the furthest of these. Test `i` along each side
// of the grid.
const uint kSfeImpostorTests = (kSfeImpostorFrames - 1u) * (kSfeImpostorFrames - 1u);
SFE_IMPOSTOR_FN float sfeImpostorTestPlace(uint i) {
    return (float(i) + 0.5f) / float(kSfeImpostorFrames - 1u);
}

// A texel of the frames of a place of `size` (0 the finest, sfeImpostorPlace) of a shape of `radius`: 2 radius over
// kSfeImpostorTexels at the finest, twice that a size coarser.
SFE_IMPOSTOR_FN float sfeImpostorTexelError(float radius, uint size) {
    return 2.0f * radius * float(1u << size) / float(kSfeImpostorTexels);
}

// How far, in the shape's own units, its impostor strays from it at its finest: what it was measured to stray by from the
// ways it is measured from (`measured`, renderModule/PictureMeasure.h: the parallax between the frames it is drawn from,
// what its frames miss), or a texel of its frames at their finest if more.
SFE_IMPOSTOR_FN float sfeImpostorError(float radius, float measured) {
    return max(sfeImpostorTexelError(radius, 0u), measured);
}

// What an impostor of a place of `size` strays by, of a shape whose finest strays by `best` (sfeImpostorError): a texel of
// its frames, or what it was measured to stray by if more, which the finest's error already holds.
SFE_IMPOSTOR_FN float sfeImpostorErrorAt(float best, float radius, uint size) {
    return max(best, sfeImpostorTexelError(radius, size));
}

// A place in the atlas as SceneImpostors' record holds it: its size, and its first cell along x and y.
SFE_IMPOSTOR_FN uint sfeImpostorPlace(uint size, uint x, uint y) {
    return size | (x << 4u) | (y << 8u);
}
SFE_IMPOSTOR_FN uint sfeImpostorPlaceSize(uint place) {
    return place & 3u;
}
SFE_IMPOSTOR_FN uint sfeImpostorPlaceX(uint place) {
    return (place >> 4u) & 15u;
}
SFE_IMPOSTOR_FN uint sfeImpostorPlaceY(uint place) {
    return (place >> 8u) & 15u;
}

// The word a walk tells of a shape wanted made in (its feedback's, atomicMin over every copy and view): the place's size
// its nearest copies want, the finest first, then the nearest depth. Its depth's float bits, never below 0, lose their
// three lowest; nothing told is all ones.
SFE_IMPOSTOR_FN uint sfeImpostorWanted(uint size, uint depthBits) {
    return (size << 29u) | (depthBits >> 3u);
}
SFE_IMPOSTOR_FN uint sfeImpostorWantedSize(uint word) {
    return word >> 29u;
}
SFE_IMPOSTOR_FN uint sfeImpostorWantedDepthBits(uint word) {
    return (word & 0x1FFFFFFFu) << 3u;
}

// Whether a copy is drawn as its impostor in a view: its error (sfeImpostorError, stretched as the copy is) shows within the
// view's threshold (`pixels`, sfeClusterPixels of it at the copy's nearest point).
SFE_IMPOSTOR_FN bool sfeImpostorShows(float pixels, float threshold) {
    return pixels <= threshold;
}
#endif
