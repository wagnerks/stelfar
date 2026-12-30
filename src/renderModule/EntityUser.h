#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>
#include "core/Paged.h"
#include "ecss/Fwd.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// Eight words an application keeps for each entity, for its shaders: g_buffer.vs reads them by the entity's id from
	// binding 37 of set 0 (TransparentPass's set too) and hands them on flat to the fragment shader (sfe_words.glsl: vWords
	// words 0-3, vWordsMore 4-7). Word 7 is the writer's kind, a nonzero number of its own. Any system writes, any thread;
	// an entity's words go when it does (RenderSystem, ENTITY_DESTROYED, before its id can be taken again).
	class EntityUser {
	public:
		static constexpr size_t kWords = 8;
		static constexpr size_t kKind = 7;
		// In place of a kind, whichever there are (GpuScene::DrawGroup::words): no writer's.
		static constexpr uint32_t kAnyKind = UINT32_MAX;
		using Words = std::array<uint32_t, kWords>;

		static EntityUser& instance();

		// `words[kKind]` 0: logged once, ignored. Words of another kind than the entity holds replace them (the later
		// writer wins), logged once per pair of kinds (LOG_ERROR "EntityUser: ..."). Unchanged words cost a compare.
		void set(ecss::EntityId entity, const Words& words);
		// The entity's words to 0 if it holds `kind`; whatever it holds with 0.
		void clear(ecss::EntityId entity, uint32_t kind = 0);
		Words get(ecss::EntityId entity) const; // all 0 for none
		// The entities whose words came, went or are of another kind since the last call: drawn by another variant of their
		// G-buffer shaders from then on (GpuScene::fragmentVariant), RenderSystem reads them into the scene again before
		// its update.
		std::vector<ecss::EntityId> takeKindChanges();

		// RenderSystem: create in its constructor (a device-local buffer, CpuAccess::None, of max(4096, a power of two past
		// the largest id written) entities x 32 bytes, holding the words written so far); stage on the main thread once the
		// frame's passes have gathered (the ids written since as runs of consecutive ids, their words copied for the frame;
		// all the words there are when an id is past the buffer), so what systems write after it, going on with the next
		// frame, waits for that one; upload on the device's thread after the passes' prepare, before the frame's commands
		// (what was staged: updateBuffer a run, queued in the frame as the transforms are; or the whole store into a new
		// buffer, the old one destroyed -- the RHI keeps it while frames still bind it); destroy in its destructor (the
		// buffer, and every entity's words). set/clear/get work before create() and after destroy(), on the CPU store alone.
		// A new buffer is written whole up to the largest id, 0s for whoever has no words. upload() runs only
		// from RenderSystem's channel step, before beginCommandList: a device-local write after the frame's uploads were
		// flushed is submitted and waited on the spot and logged (VulkanRHIResources.cpp:156-163).
		void create(RenderHardwareInterface& rhi);
		void stage();
		void upload();
		void destroy();
		// The device let go of (Render::DeviceLife), every entity's words kept: create puts them all on the next one.
		void letGoOfDevice();
		BufferHandle buffer() const;  // binding 37's, after create()
		size_t capacity() const;      // entities the buffer holds

		// For tests: the runs {first id, count} the next stage() takes; and the runs of a list of ids.
		std::vector<std::pair<uint32_t, uint32_t>> pendingRuns() const;
		static std::vector<std::pair<uint32_t, uint32_t>> runsOf(std::vector<uint32_t> ids); // sorted, unique, merged
	private:
		mutable std::mutex mMutex;
		Paged<Words> mWords;          // by entity id, of those that have any
		size_t mEnd = 0;              // past the largest id ever written: what the buffer has to hold
		std::vector<uint32_t> mDirty; // ids written since the last upload
		std::vector<ecss::EntityId> mKindChanged; // since the last takeKindChanges
		RenderHardwareInterface* mRhi = nullptr;
		BufferHandle mBuffer{};
		size_t mCapacity = 0;
		// What stage() took for upload(): runs of ids and their words, one after another; or the whole store.
		struct Staged {
			std::vector<std::pair<uint32_t, uint32_t>> runs;
			std::vector<Words> words;
			bool whole = false; // the runs are every word there is, for a new buffer: 0s between them, up to `end`
			size_t end = 0;
		};
		Staged mStaged;
		void stageAll();                 // every word there is, under the lock
		void send(const Staged& staged); // on the device's thread, under the lock
	};
}
