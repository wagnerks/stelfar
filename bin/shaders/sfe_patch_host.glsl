#ifndef SFE_PATCH_HOST_GLSL
#define SFE_PATCH_HOST_GLSL
// The copy a dense patch is drawn over (TerrainPatch::host), as the culls and the measure of what the copies ask for take
// it (gpu_cull.cs, gpu_need.cs): where its bounds, grown by `lead` metres, reach into the patch's `square` (xy its least
// world x and z, z its side; 0 none), it is drawn at its full level and asks for it whatever its size. The patch hides it
// by putting its vertices inside the square under it (sfeUnderPatch), which takes the mesh's own vertices: a coarser
// level's large triangles -- flat ground's, whose levels lose nothing -- half under and half over stood up out of the
// patch and fell away past it.
bool sfePatchHostWhole(uint entity, uint host, vec4 square, vec3 center, vec3 extents, float lead) {
    if (square.z <= 0.0 || entity != host) {
        return false;
    }
    vec2 least = square.xy - extents.xz - vec2(lead);
    vec2 most = square.xy + square.zz + extents.xz + vec2(lead);
    return all(greaterThanEqual(center.xz, least)) && all(lessThanEqual(center.xz, most));
}
#endif
