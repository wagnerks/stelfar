#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <vector>

namespace SFE {
	struct Vertex3D;
	template<class VertexType> struct Mesh;
	struct Material;

	// A voxel of a far representation: what a box of space holds, seen from far enough off that the box shows as a pixel
	// or two. It keeps how much of the light through it its contents stop along each of its axes (the GPU blends the three
	// for any direction, sfe_voxel.glsl's sfeVoxelOpacity), so a crown of leaves stays as see-through as its leaves are,
	// from the side and from above, rather than going a solid lump; and what the surface it stops the light on is like.
	// The layout the GPU reads, std430, 16 bytes.
	struct Voxel {
		// Of the light along x, y and z through the box, the share stopped inside it, of 255.
		uint8_t cover[3]{};
		// The material's own occlusion (glTF's occlusionTexture) over what stops it, of 255: none at 255.
		uint8_t occlusion = 255;
		// Its colour, sRGB, averaged in linear light over what stops it, each piece by the light it stops.
		uint8_t albedo[3]{};
		// The part of the model (VoxelPart, in the order given) most of it is of: its material, and what the material's
		// shader takes from it. Parts past 254 are 255.
		uint8_t part = 0;
		// The mean of the normals of what stops it, octahedral: x, y each as 128 + 127 of it, so an axis is kept as it is.
		uint8_t normal[2]{ 128, 128 };
		// How much those normals agree, 0 (every way) to 127 (all one way), in the low 7 bits; bit 7 set where the surface is
		// seen from both of its sides (leaves, cards): its normal then is an axis, turned toward the eye where it is drawn.
		uint8_t spread = 0;
		// Where the surface lies along the normal from the box's centre, 128 at the centre and 1 or 255 at a corner (half
		// the box's diagonal), for a voxel whose normals agree: so the surface it is drawn as runs on into its neighbours'.
		uint8_t plane = 128;
		// Quarter metres above the root of what it is of (the copy's origin): how far the wind leans it. In a model, above
		// the model's origin.
		uint8_t height = 0;
		// Roughness in the high four bits, metalness in the low four, each of 15.
		uint8_t surface = 0;
		// In a cell's aggregate, which of its copies most of it is of (CellAggregate::sources): whose own look it takes.
		// 0 in a model.
		uint16_t source = 0;
	};
	static_assert(sizeof(Voxel) == 16);

	// Four by four by four voxels of a level, those there listed in the order of their bits: what the GPU culls and draws a
	// piece at a time. 20 bytes, std430 (read as five uints).
	struct VoxelBrick {
		int16_t x = 0; // its place among the level's bricks: its voxels start at (x, y, z) * 4
		int16_t y = 0;
		int16_t z = 0;
		uint16_t count = 0;        // how many of its voxels are there
		uint32_t occupied[2]{};    // bit i + 4 j + 16 k for voxel (i, j, k) of it, low word first
		uint32_t firstVoxel = 0;   // its voxels, in order of their bits
	};
	static_assert(sizeof(VoxelBrick) == 20);

	// One size of a model's voxels.
	struct VoxelLevel {
		float edge = 0.f;          // a voxel's edge in the model's units
		float origin[3]{};         // the low corner of voxel (0, 0, 0)
		uint32_t dims[3]{};        // voxels along each axis
		uint32_t firstBrick = 0;   // VoxelModel::bricks
		uint32_t brickCount = 0;
		uint32_t firstVoxel = 0;   // VoxelModel::voxels
		uint32_t voxelCount = 0;
		// What the level strays from the triangles by, in the model's units: its edge, or what it was measured to stray by
		// if more (a level a copy is drawn at by itself, VoxelModel), and no less than a finer level's.
		float error = 0.f;
	};

	struct VoxelModelStats {
		uint32_t triangles = 0;    // read from the parts
		uint32_t closedParts = 0;  // parts that bound a body, filled inside (one that does not bound one is not)
		uint32_t pictures = 0;     // textures read
		uint32_t missingPictures = 0; // named by a material and not read: taken as plain
		float buildMs = 0.f;
		float measureMs = 0.f;     // of that, measuring the levels against the triangles
	};

	// A model's far representation, made from its triangles and its materials' textures in the model's own space: voxels
	// of several sizes, each twice the edge of the one before, down from one about the whole model's size to the finest
	// worth drawing in place of its triangles, and on past that, for the scene's cells only, to the finest a cell's
	// aggregate takes (VoxelModelOptions::finest). A copy shown far enough off that a level's voxels show within the
	// screen's error is drawn as those, never finer than `alone` (each level's error, sfe_voxel.glsl's sfeVoxelShows); a
	// cell of the scene's tree makes its aggregate from its copies' at any level (SceneAggregates). Shared by every copy of
	// the model.
	//
	// Each level is made from the triangles themselves, never from the level under it: light is sent through every voxel
	// along each axis in a few rays a side (VoxelModelOptions::samples), each ray as wide as its share of the side, and what
	// each stops is taken from the textures at that width -- of a cut-out, the share of its texels past the cutoff -- so a
	// level's every voxel stops what its triangles do, along each axis. What the surface in a voxel is like -- its colour,
	// normals, plane and how opaque the plane is -- is taken from each triangle's very piece inside the box, however small,
	// each by the light it stops seen along the three axes together (VoxelGather). A part that bounds a body (its triangles
	// closed and facing out) is filled inside along each ray, so a body stays a body when its surface slips past the light
	// between two voxels; the body's inside is kept one voxel deep, what lies deeper being hidden by that.
	//
	// Each level a copy is drawn at by itself is measured against the triangles as every far form is
	// (renderModule/PictureMeasure.h): both drawn from the 26 ways round the model -- the axes, the edges' and the corners'
	// diagonals --, a texel half a voxel's edge, the triangles each stopping what its material does where the ray meets it
	// (its colour's picture read as wide as the ray), the voxels as the GPU draws them (VoxelRays), each picture what it
	// covers and its colour; what the two part by is what the level strays by, where that is more than its edge. A level
	// errs by no less than its edge whatever the measure says: a voxel's light is shaded by one normal, which the pictures'
	// colours do not hold.
	struct VoxelModel {
		// Raised with every change to what is made or how it is kept: a cache of another version is made again.
		static constexpr uint32_t kVersion = 3;

		float lo[3]{}; // the box round the triangles
		float hi[3]{};
		std::vector<VoxelLevel> levels; // the finest first
		// The finest level a copy is drawn at by itself: those finer cost more than its triangles and are the cells' only.
		uint32_t alone = 0;
		// How to make it finer for the scene's cells, when its copies are stretched past what its levels hold
		// (SceneAggregates): its levels down to the first no larger than `finest`, in its own units, made as these were or
		// read from the cache. Null when none finer can be made. Set by whoever made it (ModelLoader), never kept in the
		// cache; any thread.
		std::function<std::shared_ptr<const VoxelModel>(float finest)> finer;
		std::vector<VoxelBrick> bricks;
		std::vector<Voxel> voxels;
		VoxelModelStats stats;

		explicit operator bool() const { return !levels.empty(); }
		// The coarsest level whose voxels, stretched by `stretch`, have an edge no larger than `edge`; the finest when none has:
		// what a cell's aggregate of voxels `edge` takes a copy's voxels at.
		uint32_t levelFor(float edge, float stretch) const;
	};

	// A part of a model to make voxels of: a mesh in the model's space and the material it is drawn with.
	struct VoxelPart {
		const Mesh<Vertex3D>* mesh = nullptr;
		const Material* material = nullptr;
	};

	// A texture's pixels as the making reads them: RGBA8, rows from the top (as glTF's texture coordinates run).
	struct VoxelPicture {
		int width = 0;
		int height = 0;
		std::vector<uint8_t> rgba;
	};

	// Where the making reads the textures the parts' materials name (MaterialTexture::path) and what keys each in the cache.
	struct VoxelTextures {
		// The pixels of a texture; false when it does not read (its slot is then taken as plain).
		std::function<bool(const std::string& path, VoxelPicture& picture)> read;
		// What keys it in the cache: a hash of its contents.
		std::function<uint64_t(const std::string& path)> key;
		// From the files themselves: TextureHandler::readPixels, and a hash of the file's bytes.
		static VoxelTextures files();
	};

	struct VoxelModelOptions {
		// What the model costs drawn by its triangles at their coarsest (its clusters' roots, or the whole of it): a level is
		// made only while its voxels cost no more (voxelCost each). 0: every triangle of the parts.
		uint32_t triangles = 0;
		// A voxel's cost in triangles.
		float voxelCost = 2.f;
		// Rays along each axis through a voxel's side, this many by this many (at most 8).
		uint32_t samples = 4;
		// The most voxels a level is made with: a finer one is not made.
		uint32_t mostVoxels = 65536;
		// The finest edge made for the scene's cells, in the model's units: levels go on past what a copy by itself may
		// cost down to the first no larger than this, as a cell's aggregate takes its copies' levels at half its own voxel
		// (SceneAggregates' modelVoxelsForCells). 0: none past what a copy may cost.
		float finest = 0.f;
	};

	// The model's voxels, made anew. Any thread; a level's voxels are made in slabs on the engine's workers (Tasks), the
	// result the same byte for byte however many there are.
	VoxelModel buildVoxelModel(std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options = {});
	// Read from the cache when it holds them for these very parts, textures and options, else made and kept there.
	VoxelModel voxelModelOf(std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options = {});

	// What a level of `model` strays from the triangles of `parts` -- the parts it was made from, or others -- by, in the
	// model's units: measured as the making measures the levels a copy is drawn at by itself (VoxelModel), but for any
	// level and not held to its edge.
	float measureVoxelLevel(const VoxelModel& model, uint32_t level, std::span<const VoxelPart> parts, const VoxelTextures& textures);

	// What the cache is keyed by: what the making reads -- each part's indices and its vertices' positions, texture
	// coordinates and normals, its material's cut-out, opacity, colour, roughness, metalness and texture scale, its
	// textures' slots and contents --, the options, the share two pictures may differ by (PictureMeasure::share) and
	// kVersion.
	uint64_t voxelModelKey(std::span<const VoxelPart> parts, const VoxelTextures& textures, const VoxelModelOptions& options);
	// The cache file for a key (BinaryCache::path).
	std::string voxelModelFile(uint64_t key);
	bool writeVoxelModel(const std::string& path, uint64_t key, const VoxelModel& model);
	// False when the file is not there, is of another key or version, is not whole, or holds voxels that do not hold
	// together (validateVoxelModel); then `model` is not to be used.
	bool readVoxelModel(const std::string& path, uint64_t key, VoxelModel& model);

	// Whether the levels hold together: the finest first, each twice the edge of the one before and erring by no less than
	// its edge or the one before, every range inside what it refers to, every brick's voxels counted by its bits and inside
	// its level. `why` the first thing that does not.
	bool validateVoxelModel(const VoxelModel& model, std::string* why = nullptr);

	// A voxel's place in its level, (i, j, k), from its brick and its bit.
	void voxelPlace(const VoxelBrick& brick, uint32_t bit, int32_t& i, int32_t& j, int32_t& k);
	// A unit vector from a voxel's octahedral normal, and back.
	void voxelNormal(const Voxel& voxel, float& x, float& y, float& z);
	void encodeVoxelNormal(float x, float y, float z, uint8_t out[2]);
	// sRGB 0..255 to linear 0..1, and back.
	float voxelLinear(uint8_t srgb);
	uint8_t voxelSrgb(float linear);
}
