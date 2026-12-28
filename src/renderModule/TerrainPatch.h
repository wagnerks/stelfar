#pragma once
#include <utility>
#include "ecss/Fwd.h"
#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The ground drawn dense near the camera (g_buffer_ground.vs, sfe_ground_patch.glsl): a square of a heightfield mesh's
	// vertices cut finer, at the mesh's heights raised or lowered by the application (sfeUserGroundOffset) and eased out
	// to the mesh at its edge; the mesh itself put out of sight under it. Where and how fine is its producer's; the
	// engine draws it (GeometryPass, with its host's textures and fragment shader).
	// The engine knows the mesh it is drawn over by the copy alone (host), never by its material or draw class: that copy,
	// where it reaches into the square, is drawn at its full level and its streaming asks for it (sfePatchHostWhole), and
	// its vertices strictly inside the square are put under the patch (sfeUnderPatch). Anything else is drawn as it is.
	struct TerrainPatch {
		TextureHandle heights{}; // R32F, a texel a mesh vertex, rows along z (its producer's)
		Math::Vec4 grid{};       // xy the world x and z of the mesh's first vertex, z its vertices' spacing, w its base height
		Math::Vec4 square{};     // xy its least world x and z, on mesh vertices; z its side, whole mesh cells (0: none);
		                         // w the finest its triangles are cut to (g_buffer_ground.tesc), the mesh's spacing
		                         // divided by a whole number
		float deepest = 0.f;     // metres the application lowers the ground at most: the mesh goes max(1, 2 deepest) under
		TextureHandle shifts{};  // RGBA32F, a texel a mesh vertex: how far it is moved, x, y and z, and w 1 where the cell
		                         // it is the first corner of is split across, 2 more where that cell is not drawn, given
		                         // finer by a model of its own: in tiles (tiledMap of
		                         // AssetsModule::heightfieldShiftTexels of the mesh's HeightfieldComponent); none, not moved
		ecss::EntityId host = ecss::INVALID_ID; // the copy whose mesh it is drawn over, the heightfield model's of `heights`
	};

	// The producer, in a pass's prepare(), main thread: this frame's patch, kept until published again.
	void publishTerrainPatch(const TerrainPatch& patch);
	const TerrainPatch& terrainPatch();
	// RenderSystem only: create (a nearest sampler, one R32F texel of 0 and one RGBA32F texel of 0s) in its constructor;
	// destroy in its destructor frees those three alone and resets the published patch to {} -- never the published
	// heights or shifts, which are the producer's: textures it keeps for as long as it publishes them; heights() the
	// published heights with the nearest sampler, or the texel of 0.
	void createTerrainPatch(RenderHardwareInterface& rhi);
	void destroyTerrainPatch();
	std::pair<TextureHandle, SamplerHandle> terrainPatchHeights();
	// The published shifts with the nearest sampler, or a texel of none (RGBA32F 0s).
	std::pair<TextureHandle, SamplerHandle> terrainPatchShifts();
}
