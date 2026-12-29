#pragma once
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include "assetsModule/modelModule/Vertex.h"
#include "assetsModule/modelModule/VertexList.h"
#include "rhi/RenderHardwareInterface.h"

#include "renderModule/GpuShared.h"

namespace SFE::Render {
#include "../../bin/shaders/sfe_limb_record.glsl"
	// A plant's limbs: what of it sways in the wind about where it hangs -- a trunk, its branches, their twigs, each sprig
	// of leaves -- so a leaf flutters on its own, swings with its twig, the twig with its branch, all of it with the trunk.
	// A model names them in a file beside it, <model less its extension>.limbs (the tree converter's, scripts/tree_lab/
	// to_model.py), and each of its vertices its own limb in its colour (Vertex3D::color, glTF COLOR_0: red and green two
	// base-256 digits, each in the middle of its step). Every model's limbs are kept here back to back in one buffer,
	// binding 38 of set 0 (TransparentPass's, CascadedShadowPass's and SkyCoverPass's sets too), which a vertex shader that
	// defines SFE_WIND_LIMBS reads (sfe_wind.glsl's sfeWindLimbs, by the rule in sfe_limbs.glsl); the first record holds
	// the numbers they are all moved by, Params group Wind.
	class Limbs {
	public:
		static constexpr const char* kMagic = "SFELIMB2"; // the file's first eight bytes, then a uint32 count, then the records
		static constexpr float kMarker = 2.f; // a colour's alpha that says its red is a limb's place (sfeOnLimb)

		static Limbs& instance();

		// The model `path`'s limbs (its .limbs beside it) put in the store, and each vertex of `meshes` naming one pointed
		// at its place (point). Any thread, before the meshes go to the device. False when it has none or its file does
		// not read (logged); its vertices are left as they are.
		bool attach(const std::string& path, const std::vector<VertexList<Vertex3D>*>& meshes);

		// The records of a .limbs file's bytes, false when they are not one.
		static bool read(const std::vector<unsigned char>& bytes, std::vector<SfeLimb>& out);
		// The records' holders from their index in the file to their place, the first of them put at `first`.
		static void place(std::vector<SfeLimb>& records, uint32_t first);
		// Each vertex naming one of `count` limbs (an alpha of 1: COLOR_0's) pointed at its place, the first of them at
		// `first`: its red that place, its alpha kMarker. A vertex naming one past `count`, or none, is left.
		static void point(std::vector<Vertex3D>& vertices, uint32_t first, uint32_t count);
		// Each limb's sums for how fast the limbs it hangs on turn its points (SfeLimb::sums, sfe_limbs.glsl's
		// sfeLimbHeldSpeedMost): over every one down to the ground, as many as a vertex's walk takes (kSfeLimbDepth), that
		// one's lean, its lean times its beat and its flutter times its flutter's beat, each times the most any of
		// `meshes`' vertices naming the limb (COLOR_0's, before point) takes of that one's turn (sfeLimbShare) times how far
		// it can be from that one's pivot: from its own pivot as far again as the pivots between, the finer turns keeping
		// it as far from theirs. The file's holders, before place.
		static void speedSums(std::vector<SfeLimb>& records, const std::vector<std::vector<Vertex3D>*>& meshes);

		// RenderSystem: create in its constructor (a device-local buffer holding the store as it is, record 0 the
		// numbers), upload in its channel step (the records added since, and the numbers; the whole store into a new
		// buffer when it outgrows the one there, the old destroyed -- the RHI keeps it while frames still bind it),
		// destroy in its destructor. A pass with a set of its own that reads them binds it each frame (bind: binding 38
		// written again when the buffer was replaced).
		void create(RenderHardwareInterface& rhi);
		void upload();
		void destroy();
		// The device let go of (Render::DeviceLife), every record kept: create puts them all on the next one.
		void letGoOfDevice();
		BufferHandle buffer() const;
		void bind(RenderHardwareInterface& rhi, DescriptorSetHandle set);
		size_t count() const; // records, the numbers' among them
	private:
		mutable std::mutex mMutex;
		std::vector<SfeLimb> mRecords{ 1 };
		size_t mSent = 0;     // records the buffer holds as they are
		size_t mCapacity = 0;
		RenderHardwareInterface* mRhi = nullptr;
		BufferHandle mBuffer{};
		std::unordered_map<uint32_t, uint32_t> mBound; // a set's id: the buffer's it was last written with
	};
}
