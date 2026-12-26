#ifndef SFE_USER_SURFACE_GLSL
#define SFE_USER_SURFACE_GLSL
// An application's own say over the G-buffer's surfaces, in two calls and one for skin: the default one (sfe_gbuffer_surface.glsl), a
// cut-out's (sfe_gbuffer_masked.glsl) and a voxel's (voxel.fs), so that what it makes of a surface is the same at every
// distance and on every kind of material. An application stands in for this file with one of the same name in its
// content's shaders/. The surface includes it at file scope after all its own declarations and before main, so a body
// here may read everything declared there: the surface's inputs (FragPos, TBN, the texture coordinates, vSurface,
// vPiece, vRest), the material's textures, its entry pc in the material table (whose user lanes, pc.user, are the
// application's), uvOf and the helpers of sfe.glsl and sfe_material.glsl. It may declare inputs of its own at locations
// the vertex shader writes (an entity's words in sfe_words.glsl), its own frame data in the user frame set, set 3,
// bindings 40-95 (UserFrameSet.h), which every pipeline compiling this hook lays out and binds, and file-scope
// variables to carry what the first call finds over to the second. How far the surface goes over a pixel right
// and up is in sfePlaceX and Y, sfeRestX and Y (vRest) and sfeTurnX and Y (its normal), taken before any branch
// (sfe_surface_steps.glsl): it takes no derivative of its own. It reads nothing that a shader including the surface
// declares after its include.
//
// sfeUserSurface is given the surface's linear albedo (its colour map's, after a triplanar texture and a shader's own
// style, times the material's own colour), its world normal (after the normal map, the clear coat's flattening and a
// triplanar texture's normals), and the roughness and the metalness as the material and its maps give them. It may
// change all four and may discard the fragment. The surface then dissolves a piece of a cut-out material
// (sfe_user_dissolve.glsl), takes a cut-out's normal from its geometry, asks how much skin scatters (sfeUserSkin), writes the albedo
// and the normal, and works the roughness and the metalness on for the scatter under the skin, the clear coat and the maps.
//
// sfeUserSurfaceLate is given the roughness and the metalness so worked, the specular factor (the material's, by its
// specular map) and the clear coat's strength, and may change all four. The surface then filters the roughness by how the normal spreads in the pixel, and writes the four clamped.
//
// A cut-out's surface (g_buffer_masked.fs: leaves, needles, cards) calls both after its cut, given what it has: FragPos,
// the texture coordinates, TBN, vSurface, vPiece, vRest, the material's textures, pc and uvOf. As the default surface
// does a cut-out, it keeps its own normal (the hook's is not written). With the cut-out pre-pass (GeometryPass) its depth is
// laid before either call, so a body that discards a fragment of a cut-out leaves that depth with nothing written at it.
//
// A surface with no maps defines SFE_SURFACE_UNMAPPED before it includes this file: a voxel of the scene's copies drawn
// far (voxel.fs), or a texel of a copy's impostor (impostor.fs), its colour, normal, roughness and metalness the voxel's
// or the impostor's frames', worked out from the model's maps when they were made. Its inputs are then values it sets at the point it hit before the calls, not interpolated: FragPos
// the point in the world, TBN a frame round the normal (its third column), vRest and vSurface the point as the
// triangles' vertex gives them -- in the copy's own space at rest, and in world metres from the copy's origin (a voxel
// of a cell, in those of the copy it was made of; one made of none, the point in the world for both) --, vRestNormal the
// normal in that same space as gl_FrontFacing turns it (so `gl_FrontFacing ? vRestNormal : -vRestNormal` is the normal,
// already toward the eye), vPiece the voxel's (the impostor's copy's) share of the way a dissolve goes, pc its material's entry, and sfeSurfaceOcclusion the occlusion its maps gave it (1 open, as an
// occlusion map's channel reads). It has no texture coordinates, no uvOf and none of the material's textures: a body
// reads none of them under SFE_SURFACE_UNMAPPED. Its words (sfe_words.glsl) are those of the copy the voxel or the
// impostor is of. It calls
// both and writes as the triangles' surface does: a cut-out keeps its own normal.
//
// sfeUserSkin is asked only of a material that is skin (MaterialComponent::skin, `skin`, over 0) and not a cut-out, by the
// default surface alone: how much the texel of linear albedo `linAlb` (sfeUserSurface's) scatters the light under it, 0 to 1.
// Where one texture has the skin and what is not skin on it (eyes, teeth, brows), an application tells them apart here; a
// SUBSURFACE map, which says it texel by texel, needs none of it and is taken where it gives more.
//
// The engine's own: the surface as its material and maps give it, skin all of it as much as the material says.
void sfeUserSurface(inout vec3 linAlb, inout vec3 Nw, inout float roughness, inout float metallic) {
}

void sfeUserSurfaceLate(inout float roughness, inout float metallic, inout float specF, inout float coat) {
}

float sfeUserSkin(vec3 linAlb, float skin) {
    return skin;
}
#endif
