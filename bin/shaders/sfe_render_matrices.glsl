#ifndef SFE_RENDER_MATRICES_GLSL
#define SFE_RENDER_MATRICES_GLSL
// The camera's block the renderer writes every frame and every shader reads (SharedMatrices), std140.
// Shared with C++: systemsModule/systems/RenderSystem.h is its home (renderModule/GpuShared.h).
#include "sfe_shared.glsl"

struct SfeRenderMatrices {
    mat4 projection;
    mat4 view;
    mat4 PV; // jittered, what the rasterizer uses
    // Unjittered, this frame and the last: the G-buffer's motion vectors are the difference of the two, and the jitter
    // would show up in them as a wobble that TAA then chases.
    mat4 PVNoJitter;
    mat4 prevPVNoJitter;
    // The scene's wind for the vertex shaders: xz the unit direction it blows along, y its strength, w the clock in
    // seconds (sfe_wind.glsl). The one before is last frame's, so a swaying leaf's motion vector is right too.
    vec4 wind;
    vec4 windBefore;
    // Of the matrices above, as the GPU gets them (of the jittered projection): screen passes put world positions back
    // together from depth.
    mat4 invProjection;
    mat4 invView;
    // xyz where this frame's eye is, and the last one's, as the world has them: invView's own is worked back from the view
    // and off by a float's last digits. What sfeClipFromEye (sfe_from_eye.glsl) tells points from.
    vec4 eye;
    vec4 eyeBefore;
    // The room the environment was seen in (Render::Environment::Room, sfe_environment_room.glsl): xyz where from, w 1 if
    // there is one; its box's least and greatest corners.
    vec4 roomEye;
    vec4 roomLow;
    vec4 roomHigh;
    // The ground drawn dense near the camera (TerrainPatch) as its producer published it in prepare; its heights are
    // binding 35 of the frame set. Written after every pass's prepare (RenderSystem::updateTerrainPatch), with the three
    // after them.
    // x TerrainPatch::deepest: metres the application lowers it at most; y the pixels a piece of it comes out at the
    // least, z the pixels its shape may stray from its pieces (g_buffer_ground.tesc); w TerrainPatch::host, as a float
    // (whole up to 2^24; -1 none): the copy whose mesh it is drawn over (sfeUnderPatch).
    vec4 patchDeepest;
    vec4 patchGrid;   // TerrainPatch::grid: xy the mesh's first vertex's world x and z, z their spacing, w its base height
    vec4 patchSquare; // TerrainPatch::square: xy its least x and z, z its side, w its spacing; a zero side, none
    vec4 screen;      // the picture drawn: width, height in pixels, 1 / width, 1 / height
    vec4 sun;         // xyz the way towards the sun, of unit length, w 1; w 0 with no sun this frame (then straight up)
    // x the levels the surfaces' textures are read finer by, where the temporal resolve draws the render up (-1 at half);
    // yzw none.
    vec4 detail;
};

#endif
