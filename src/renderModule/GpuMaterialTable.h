#pragma once

#include <array>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "componentsModule/MaterialComponent.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// One material as the shaders read it (SfeMaterial.h).
	struct SfeMaterial;

	// One entry per distinct material, keyed by MaterialRules::materialHash and counted by the instances using it.
	// An index stays valid while it is held; a released one is reused, so editing a material (a slider drag gives
	// a new hash per step) does not grow the table.
	class GpuMaterialTable {
	public:
		// Defined in the .cpp, where SfeMaterial is whole.
		GpuMaterialTable();
		~GpuMaterialTable();

		// Any thread. Every acquire is matched by one release of the index it returned. `measured`: a hold whose copies tell
		// what their textures are asked for (TextureStreaming): the scene's culls (GpuScene), which measure them, or a pass
		// drawing them by itself that tells of them (TextureStreaming::Copies). A material held by anything else holds its
		// textures whole. A release says whose hold it lets go of.
		uint32_t acquire(const ComponentsModule::MaterialComponent& material, bool measured = false);
		void release(uint32_t index, bool measured = false);
		// Any thread. One more hold of an index already held, matched by one more release: what acquire does for a
		// material its caller has the index of already, without working out its hash again.
		void hold(uint32_t index, bool measured = false);
		// Drops every entry, for a caller about to acquire everything again.
		void reset();
		// Main thread. Uploads entries changed since the last call and returns the buffer to bind.
		BufferHandle upload();
		// The buffer let go of (Render::DeviceLife), the entries kept: the next upload puts them all on a new one.
		void letGoOfDevice();

		// The maps of every transparent material (albedo, normal, roughness, transmission), each once, in slot order; an
		// empty handle means no texture. The transparent pass binds them all as one array so a single indirect call can
		// draw every instance in depth order. No more: Direct3D 11 has 16 samplers a stage, and an array takes one a slot.
		static constexpr size_t kTransparentTextureSlots = 8;
		std::vector<TextureHandle> transparentTextures();

		// For tests.
		size_t liveEntries();
		// A copy of the entry at `index` as it is uploaded; a default one out of range.
		SfeMaterial entry(uint32_t index);

	private:
		struct EntryState {
			uint64_t hash = 0;
			uint32_t refs = 0;
			uint32_t measuredRefs = 0; // of refs, those whose copies are measured or told
			std::array<uint32_t, 4> slots{}; // its maps among the transparent textures, 0: none
		};

		uint32_t acquireTransparentSlot(TextureHandle texture);
		void releaseTransparentSlot(uint32_t slot);

		// Slot 0 is the untextured fallback and never released.
		std::vector<TextureHandle> mTransparentTextures{ TextureHandle{} };
		std::vector<uint32_t> mTransparentRefs{ 0 };
		std::mutex mMutex;
		std::unordered_map<uint64_t, uint32_t> mIndexByHash;
		std::vector<SfeMaterial> mEntries;
		std::vector<EntryState> mStates;
		std::vector<uint32_t> mFree;
		std::vector<uint32_t> mDirty; // entries to upload
		size_t mCapacity = 0;
		BufferHandle mBuffer;
	};
}
