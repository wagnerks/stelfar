#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace SFE {
	struct Material;
	struct Vertex3D;
	template <class VertexType> struct MeshObject;
	using MeshObject3D = MeshObject<Vertex3D>;
}
namespace SFE::ComponentsModule { struct HeightfieldComponent; }
namespace SFE::Render { struct TextureHandle; }

namespace AssetsModule {
	class Model;

	// A heightfield's mesh is cut into square chunks of this many cells a side, each a mesh with its own levels of
	// detail.
	inline constexpr int kTerrainChunkCells = 32;
	// The engine's shader for a heightfield's mesh (bin/shaders/g_buffer_terrain.fs): tiling layers of the texture
	// arrays in its material's DIFFUSE (rgb colour, a height) and NORMALS (rg normal, b roughness, a occlusion), the
	// first where the ground is level, the second where it is steep. An application stands in for it with its own file
	// of the same name in its content's shaders/.
	inline constexpr const char* kTerrainFS = "shaders/g_buffer_terrain.fs";

	// The height of a heightfield's mesh at x/z in its local space -- `heights` as HeightfieldComponent holds them,
	// `samples` a side over `size` metres -- on the grid's triangle there, each cell split along the diagonal from its +x
	// corner to its +z one: the very triangle drawn there but where the field's shifts and diagonals move it onto a
	// crease (by under half a cell, the height between the grid's and the crease's). Its gradient comes back through
	// `slopeX` and `slopeZ` when asked for. 0 for fewer than 2 samples or fewer heights than samples squared.
	float heightfieldHeight(const std::vector<float>& heights, int samples, float size, float x, float z,
		float* slopeX = nullptr, float* slopeZ = nullptr);

	// The mesh of `field`, kept as the asset `assetPath` (that asset if it is there already): chunks of
	// kTerrainChunkCells cells, each a mesh with `material` and its own bounds and levels of detail (kept on disk by
	// the field's key: cache/terrain_chunk_lods4_<key ^ kTerrainChunkCells>), listed from the middle out, the one round
	// the middle first, so the ground nearer the camera is drawn first. Its texCoords
	// carry the local x/z in metres, texCoords1.x the height: what kTerrainFS shades from. A field with shifts has its
	// vertices drawn moved by them, their texCoords and heights where they are drawn, their normals square to where their
	// neighbours are drawn; with diagonals, each cell split as they say; the cells given finer
	// (HeightfieldFine) left out. Null if the field has fewer than 2 samples or
	// fewer heights than samples squared.
	Model* heightfieldModel(const SFE::ComponentsModule::HeightfieldComponent& field, const SFE::Material& material,
		const std::string& assetPath);

	// The field's heights as an R32F texture, a texel a sample, row by row along z as HeightfieldComponent holds them: what
	// a shader reads the ground's height from (exact at the samples, the cell's triangle between them its own to split).
	// With cells given finer (HeightfieldFine) their heights follow in rows under those (sfeScatterGround reads them).
	// Without `finer`, the samples alone, whatever cells are given finer: square, for what reads it by a share of the field.
	// Kept as an asset by the field's key, made the first time it is asked for, on the device's thread or before the
	// renderer; its heights given anew in it where the field is laid anew (heightfieldRelaid), the handle the same. Empty for a
	// field with fewer heights than samples squared.
	SFE::Render::TextureHandle heightfieldHeightsTexture(const SFE::ComponentsModule::HeightfieldComponent& field, bool finer = true);

	// What is drawn of `field` made to show its heights as they are now over `width` x `depth` of its samples from (x, z), its
	// key and all else of it as they were (SFE::Ground::relay, which is how to change them): its heights' textures, and of
	// `pieces`, the meshes of the model made of it (heightfieldModel), those that reach there -- their vertices, their boxes and
	// how far their levels of detail stray, the triangles the same. The world's thread.
	void heightfieldRelaid(const SFE::ComponentsModule::HeightfieldComponent& field, const std::vector<SFE::MeshObject3D*>& pieces,
		int x, int z, int width, int depth);
	// Whether what is drawn of the fields of `field`'s key shows its heights: not once one of them was laid anew and this one has
	// the heights it was made of, or other ones.
	bool heightfieldShown(const SFE::ComponentsModule::HeightfieldComponent& field);

	// The field's shifts and diagonals as a texture's RGBA32F texels, a texel a sample: x, y, z its shift, w 1 where the
	// cell it is the first corner of is split across (HeightfieldComponent::diagonals), and 2 more where that cell is given
	// finer and not drawn (HeightfieldFine); what TerrainPatch::shifts holds. Empty if it has none of them.
	std::vector<float> heightfieldShiftTexels(const SFE::ComponentsModule::HeightfieldComponent& field);
}
