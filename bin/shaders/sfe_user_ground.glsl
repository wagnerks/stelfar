#ifndef SFE_USER_GROUND_GLSL
#define SFE_USER_GROUND_GLSL
// The application's say in the ground drawn dense near the camera (sfe_ground_patch.glsl, g_buffer_ground.vs): how far
// it raises or lowers that ground at a place, and where it does at all. The engine takes all of the offset inside the
// square and eases it out to none over its outer cell of the terrain's mesh (sfeGroundPatchTake), adding it to the
// mesh's own height there; and it puts the terrain's own mesh under the square at least twice as deep as the deepest the
// application lowers it, which the patch's producer gives (TerrainPatch::deepest). The mesh's triangles in the square are
// cut finer (g_buffer_ground.tesc) only where the application says it raises or lowers the ground: elsewhere they are
// drawn as they are and cost what the mesh does, the terrain's shader run for blocks of four pixels along every edge
// of the pieces it would be cut into. An application stands in for this file with one of the same name in its content's
// shaders/. It is included at file scope by g_buffer_ground.vs, .tesc and .tese alone, after their SharedMatrices block,
// named `matrices`, which the application's copy may read. These defaults leave the ground as the terrain's mesh has it.
//
// The application's own frame data is in the user frame set, set 3, bindings 40-95 (UserFrameSet.h), which the ground
// patch's pipeline lays out and binds: what the application's copy reads of its own is declared there.

// Metres the ground is raised at world `xz` (lowered where it is below zero), filtered over `footprint` metres either
// way: the spacing of the vertices it is drawn with there.
float sfeUserGroundOffset(vec2 xz, float footprint) {
    return 0.0;
}

// Whether the ground is raised or lowered anywhere about the line from world `a` to `b` (an edge of the mesh, a cell
// across at most), as far round it as sfeUserGroundOffset's own reach: false, and none of it is cut finer. The same
// either way round (a and b swapped), so the two triangles either side of an edge cut it alike.
bool sfeUserGroundPressed(vec2 a, vec2 b) {
    return false;
}

#endif
