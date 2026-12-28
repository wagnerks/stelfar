#ifndef SFE_LOD_GLSL
#define SFE_LOD_GLSL
// Which level of a mesh's chain is drawn: one text for the scene's culls (gpu_cull.cs) and for C++ (renderModule/LodRule.h),
// where a pass that picks the levels of its own instances takes it. So it is written in what GLSL and C++ share --
// scalars, uint, a fixed array parameter, max, f-suffixed literals, no vectors and no includes -- and every function is
// SFE_LOD_FN, which C++ makes inline.
#ifndef SFE_LOD_FN
#define SFE_LOD_FN
#endif

// The pixels one unit of radius covers one unit away on a screen 1080 lines high, whatever the frame's own: a level is
// picked by how big the mesh looks, not by how many pixels the frame has (4K, a render scale), and lodPixels are pixels
// of such a screen. projYY the projection's [1][1], 1 / tan(fovY / 2).
SFE_LOD_FN float sfeLodPixelsPerUnit(float projYY) {
    return 540.0f * projYY;
}

// How many pixels of a frame `lines` high, each way, one texel of an effect worked out at half size stands for (SSAO):
// two up to 2160 lines, four from there, and so on -- by the same screen 1080 lines high, such an effect has as many
// texels on a 4K frame as on a 1080 one, and never fewer than there however many lines the frame has.
SFE_LOD_FN uint sfeHalfSizePixels(float lines) {
    return 2u * max(1u, uint(lines / 1080.0f));
}

// And one worked out at full size (the sun's shadow over what is drawn): one up to 2160 lines, two from there.
SFE_LOD_FN uint sfeFullSizePixels(float lines) {
    return max(1u, uint(lines / 1080.0f));
}

// The share of the mesh's extent a coarser level may stray by: what it changes, its error times the mesh's extent on
// screen (at most twice the radius of its world bounds), stays under lodPixels. pixelsPerUnit the pixels a unit of
// radius covers a unit away, distance the eye's from the nearest point of its box
// (one who stands at the end of a pole sees it from there, not from its middle); each step of bias doubles the pixels. In a
// shadow cascade (texelsPerMetre above 0) never finer than the map's texels show, which in a far one is coarser than
// the camera's pixels ask.
SFE_LOD_FN float sfeLodAllowed(float lodPixels, uint bias, float radius, float pixelsPerUnit, float distance, float texelsPerMetre) {
    float allowed = lodPixels * float(1u << bias) / max(2.0f * radius * pixelsPerUnit / max(distance, 1e-3f), 1e-6f);
    if (texelsPerMetre > 0.0f) {
        allowed = max(allowed, lodPixels / max(2.0f * (radius * texelsPerMetre), 1e-6f));
    }
    return allowed;
}

// The coarsest level of a chain of lodCount that strays from the full mesh by no more than `allowed` and has lost no
// piece wider than `allowedLost`: errors and lost are those of levels 1 on, shares of the mesh's extent growing down the
// chain (MeshLod's, GpuMesh::lodErrors and lodLost). The two are sfeLodAllowed of their own pixels: an edge moved by a
// few pixels keeps the shape, a twig a few pixels wide gone leaves a stroke out of it.
SFE_LOD_FN uint sfeLodLevel(const float errors[6], const float lost[6], uint lodCount, float allowed, float allowedLost) {
    uint level = 0u;
    for (uint l = 1u; l < lodCount; ++l) {
        if (errors[l - 1u] <= allowed && lost[l - 1u] <= allowedLost) {
            level = l;
        }
    }
    return level;
}
#endif
