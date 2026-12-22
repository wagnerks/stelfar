#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// The resources of one kind a backend keeps, found by a handle's id: its slot and the slot's generation (handleSlot,
	// handleGeneration). Stored and let go of from any thread under a lock of the pool's own; looked up from any thread
	// without one, a few loads, as the recording of a frame does for every resource it names. A slot never moves once
	// made: the slots are in chunks never reallocated, so what get() gives holds while the resource lives, whatever is
	// stored meanwhile on another thread. Whether an id is live is its slot's stamp, the generation and liveness in one
	// word: written last when a resource is stored, first when it is let go of.
	//
	// T has `generation` and `live`, kept as the stamp has them for code that walks the resources (forEachLive).
	template <typename T>
	class HandlePool {
	public:
		HandlePool() = default;
		HandlePool(const HandlePool&) = delete;
		HandlePool& operator=(const HandlePool&) = delete;
		~HandlePool() { clear(); }

		// `value` in a slot let go of before, or a new one; its id. UINT32_MAX when every slot is taken.
		uint32_t store(T value) {
			std::lock_guard lock(mMutex);
			uint32_t index = 0;
			if (!mFree.empty()) {
				index = mFree.back();
				mFree.pop_back();
			}
			else {
				index = mCount.load(std::memory_order_relaxed);
				if (index >= kHandleSlotMask) {
					return UINT32_MAX;
				}
				auto& chunk = mChunks[index >> kChunkBits];
				if (!chunk.load(std::memory_order_relaxed)) {
					chunk.store(new Slot[kChunkSize], std::memory_order_release);
				}
				mCount.store(index + 1, std::memory_order_release);
			}
			Slot& slot = *slotAt(index);
			const uint32_t generation = slot.stamp.load(std::memory_order_relaxed) >> 1;
			value.generation = generation;
			value.live = true;
			slot.value = std::move(value);
			slot.stamp.store((generation << 1) | 1u, std::memory_order_release);
			return index | (generation << kHandleSlotBits);
		}

		// The resource `id` names, or null when it was let go of (or never was).
		T* get(const uint32_t id) const {
			const uint32_t index = handleSlot(id);
			if (index >= mCount.load(std::memory_order_acquire)) {
				return nullptr;
			}
			Slot* slot = slotAt(index);
			if (slot->stamp.load(std::memory_order_acquire) != ((handleGeneration(id) << 1) | 1u)) {
				return nullptr;
			}
			return &slot->value;
		}

		// The slot `id` names emptied and handed out again under the next generation, so no id ever repeats: a cache keyed
		// by id never takes the resource made after for the one it knew. A slot whose generations have run out is never
		// handed out again (one dead slot per 4096 let go of). False when `id` is not live.
		bool recycle(const uint32_t id) {
			std::lock_guard lock(mMutex);
			T* value = get(id);
			if (!value) {
				return false;
			}
			const uint32_t index = handleSlot(id);
			const uint32_t next = handleGeneration(id) + 1;
			slotAt(index)->stamp.store(next << 1, std::memory_order_release);
			*value = T{};
			value->generation = next;
			value->live = false;
			if (next < kHandleGenerationMask) {
				mFree.push_back(index);
			}
			return true;
		}

		// f(id, resource) for each live one. Others may store meanwhile (what they store while the walk goes may be left
		// out of it; what is walked is whole, as its stamp is written last); nothing may be let go of meanwhile by anyone
		// but the walking thread (cleanup, or the device's thread, which every release goes through).
		template <typename F>
		void forEachLive(F&& f) {
			const uint32_t count = mCount.load(std::memory_order_acquire);
			for (uint32_t index = 0; index < count; ++index) {
				Slot* slot = slotAt(index);
				const uint32_t stamp = slot->stamp.load(std::memory_order_acquire);
				if (stamp & 1u) {
					f(index | ((stamp >> 1) << kHandleSlotBits), slot->value);
				}
			}
		}

		// Every slot gone, ids starting again from the first (cleanup, with the device let go of).
		void clear() {
			std::lock_guard lock(mMutex);
			for (auto& chunk : mChunks) {
				delete[] chunk.exchange(nullptr, std::memory_order_acq_rel);
			}
			mCount.store(0, std::memory_order_release);
			mFree.clear();
		}

	private:
		static constexpr uint32_t kChunkBits = 10;
		static constexpr uint32_t kChunkSize = 1u << kChunkBits;
		static constexpr uint32_t kChunks = (kHandleSlotMask >> kChunkBits) + 1;

		struct Slot {
			T value{};
			std::atomic<uint32_t> stamp{ 0 }; // generation << 1 | live
		};

		Slot* slotAt(const uint32_t index) const {
			return mChunks[index >> kChunkBits].load(std::memory_order_acquire) + (index & (kChunkSize - 1));
		}

		std::array<std::atomic<Slot*>, kChunks> mChunks{};
		std::atomic<uint32_t> mCount{ 0 }; // slots handed out at least once
		std::vector<uint32_t> mFree;
		std::mutex mMutex;
	};
}
