#ifndef SFE_GROUND_PATCH_GLSL
#define SFE_GROUND_PATCH_GLSL
// The ground drawn dense near the camera (TerrainPatch.h): a square of the terrain's mesh, its very triangles
// (g_buffer_ground.vs builds their corners) cut finer where the application raises or lowers the ground about them
// (g_buffer_ground.tesc, sfeUserGroundPressed) and raised or lowered as it has it (g_buffer_ground.tese,
// sfeUserGroundOffset: sfe_user_ground.glsl's, which g_buffer_ground.vs, .tesc and .tese alone include), eased out to the
// mesh at its edge (sfeGroundPatchTake), where the mesh itself -- the copy it is drawn over, TerrainPatch::host -- is put
// out of sight under it (sfeUnderPatch).
// Included after the SharedMatrices block, named `matrices`, whose square, grid and deepest (TerrainPatch) it reads; it
// binds nothing itself, and includes nothing of the application's.

// How much of the application's offset (sfeUserGroundOffset) the ground drawn dense near the camera
// (g_buffer_ground.vs) takes at `xz`: all of it but for its outer cell of the terrain's mesh, over which it eases out to
// none at its edge, where it meets the terrain's own mesh. None outside it, or with none.
float sfeGroundPatchTake(vec2 xz) {
    vec4 square = matrices.patchSquare;
    if (square.z <= 0.0) {
        return 0.0;
    }
    vec2 local = xz - square.xy;
    float edge = min(min(local.x, local.y), min(square.z - local.x, square.z - local.y));
    return smoothstep(0.0, matrices.patchGrid.z, edge);
}

// How far, at the least, the mesh the patch is drawn over is put down under it; deeper still where the application
// lowers the patch further (twice TerrainPatch::deepest, matrices.patchDeepest.x), so that the mesh's cells round the
// square's edge, sloping down from it, stay under the ground sfeGroundPatchTake eases out.
const float kSfeGroundUnder = 1.0;

// `world` on a copy of `entity` (its transform's index): put out of sight under the dense patch if it is the copy the
// patch is drawn over (TerrainPatch::host, matrices.patchDeepest.w) and the vertex lies strictly inside the square; those
// on its edge stay, so that the mesh round it is whole. The culls draw that copy whole there (sfePatchHostWhole): its own
// vertices, which the patch's square lies on.
vec3 sfeUnderPatch(vec3 world, uint entity) {
    vec4 square = matrices.patchSquare;
    if (square.z > 0.0 && float(entity) == matrices.patchDeepest.w) {
        vec2 local = world.xz - square.xy;
        float margin = 0.5 * matrices.patchGrid.z;
        if (all(greaterThan(local, vec2(margin))) && all(lessThan(local, vec2(square.z - margin)))) {
            world.y -= max(kSfeGroundUnder, 2.0 * matrices.patchDeepest.x);
        }
    }
    return world;
}

#endif
