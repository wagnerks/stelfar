#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <vector>

namespace SFE::Render {
	// Memory a write asked off the device's thread is copied into once, by the thread that asks it: slices of mapped upload
	// chunks the device's thread then records a copy from, so the device's thread copies no bytes of it. Any thread takes a
	// slice; the device's thread gives each back once the copy reading it is recorded, with the mark the GPU will be past
	// when that copy is done (D3D12: the next fence value; Vulkan: the waits on frame slots). A chunk is taken from again
	// only once no slice of it is out and the GPU is past every mark given back with them, and let go of once it has stood
	// free for kPatience collects: a load writes hundreds of megabytes through it, a frame a few. A write bigger than half a
	// chunk gets a chunk of its own, let go of once it is done with.
	class UploadArena {
	public:
		// How many collects (one a frame) a chunk may stand free before it is let go of.
		static constexpr uint32_t kPatience = 300;
		struct Chunk {
			void* native = nullptr;    // the backend's upload buffer
			void* allocation = nullptr; // and its memory, where the backend keeps it apart (VMA)
			uint8_t* data = nullptr;   // mapped for good
			size_t size = 0;
		};
		struct Slice {
			uint32_t chunk = UINT32_MAX;
			size_t offset = 0;
			size_t size = 0;
			uint8_t* data = nullptr;
			void* native = nullptr;
			void* allocation = nullptr;
			explicit operator bool() const { return data != nullptr; }
		};
		// `make` gives a chunk of at least the size asked (false: none); `free` lets one go. Both from any thread.
		using Make = std::function<bool(size_t size, Chunk& out)>;
		using Free = std::function<void(Chunk& chunk)>;

		UploadArena(size_t chunkSize, Make make, Free free) : mChunkSize(chunkSize), mMake(std::move(make)), mFree(std::move(free)) {}
		~UploadArena() { clear(); }
		UploadArena(const UploadArena&) = delete;
		UploadArena& operator=(const UploadArena&) = delete;

		// Any thread. `size` bytes at `align`: written by the caller, then handed to the device's thread with what to copy.
		Slice take(const size_t size, const size_t align) {
			std::lock_guard lock(mMutex);
			if (size > mChunkSize / 2) {
				const uint32_t index = add(size, true);
				if (index == UINT32_MAX) {
					return {};
				}
				return slice(index, 0, size);
			}
			if (mOpen != UINT32_MAX) {
				auto& open = mChunks[mOpen];
				const size_t at = roundUp(open.used, align);
				if (at + size <= open.chunk.size) {
					open.used = at + size;
					return slice(mOpen, at, size);
				}
				open.closed = true;
				mOpen = UINT32_MAX;
			}
			uint32_t reuse = UINT32_MAX;
			for (uint32_t i = 0; i < mChunks.size(); ++i) {
				auto& entry = mChunks[i];
				if (entry.free) {
					reuse = i;
					break;
				}
			}
			if (reuse == UINT32_MAX) {
				reuse = add(mChunkSize, false);
				if (reuse == UINT32_MAX) {
					return {};
				}
			}
			auto& entry = mChunks[reuse];
			entry.free = false;
			entry.idle = 0;
			entry.closed = false;
			entry.used = size;
			entry.mark = 0;
			mOpen = reuse;
			return slice(reuse, 0, size);
		}

		// The device's thread. The copy reading `slice` is recorded; the GPU is done with it once past `mark`.
		void giveBack(const Slice& slice, const uint64_t mark) {
			std::lock_guard lock(mMutex);
			if (slice.chunk >= mChunks.size()) {
				return;
			}
			auto& entry = mChunks[slice.chunk];
			entry.mark = (std::max)(entry.mark, mark);
			if (entry.out > 0) {
				--entry.out;
			}
		}

		// The device's thread. The GPU is past `done`: chunks every slice of which is back and done with are taken from again,
		// one of a write's own let go of, as is one free for kPatience collects.
		void collect(const uint64_t done) {
			std::vector<Chunk> gone;
			{
				std::lock_guard lock(mMutex);
				const auto letGo = [&](Entry& entry) {
					gone.push_back(entry.chunk);
					entry = Entry{};
					entry.dead = true;
				};
				for (auto& entry : mChunks) {
					if (entry.free && ++entry.idle >= kPatience) {
						letGo(entry);
						continue;
					}
					if (entry.free || !entry.closed || entry.out > 0 || entry.mark > done || !entry.chunk.data) {
						continue;
					}
					if (entry.own) {
						letGo(entry);
					}
					else {
						entry.free = true;
						entry.used = 0;
					}
				}
			}
			for (auto& chunk : gone) {
				mFree(chunk);
			}
		}

		// Every chunk let go of: the device idle, nothing out.
		void clear() {
			std::vector<Chunk> gone;
			{
				std::lock_guard lock(mMutex);
				for (auto& entry : mChunks) {
					if (entry.chunk.data) {
						gone.push_back(entry.chunk);
					}
				}
				mChunks.clear();
				mOpen = UINT32_MAX;
			}
			for (auto& chunk : gone) {
				mFree(chunk);
			}
		}

		// For a test: how many chunks are made now (a write's own counted until it is let go of).
		size_t chunksMade() const {
			std::lock_guard lock(mMutex);
			return static_cast<size_t>(std::count_if(mChunks.begin(), mChunks.end(), [](const Entry& e) { return e.chunk.data != nullptr; }));
		}

	private:
		struct Entry {
			Chunk chunk;
			size_t used = 0;
			uint32_t out = 0;   // slices taken and not given back
			uint64_t mark = 0;  // the GPU done with every slice given back once past it
			bool closed = false; // no more slices taken from it until it is free again
			bool free = false;
			uint32_t idle = 0;  // collects it has stood free
			bool own = false;   // a write's own: let go of, not taken from again
			bool dead = false;  // its place kept, empty, after its chunk was let go of
		};

		static size_t roundUp(const size_t value, const size_t align) {
			return align > 1 ? (value + align - 1) / align * align : value;
		}

		uint32_t add(const size_t size, const bool own) {
			Chunk chunk;
			if (!mMake(size, chunk) || !chunk.data) {
				return UINT32_MAX;
			}
			Entry entry;
			entry.chunk = chunk;
			entry.own = own;
			entry.closed = own;
			entry.used = own ? size : 0;
			for (uint32_t i = 0; i < mChunks.size(); ++i) {
				if (mChunks[i].dead) {
					mChunks[i] = entry;
					return i;
				}
			}
			mChunks.push_back(entry);
			return static_cast<uint32_t>(mChunks.size() - 1);
		}

		Slice slice(const uint32_t index, const size_t offset, const size_t size) {
			auto& entry = mChunks[index];
			++entry.out;
			return { index, offset, size, entry.chunk.data + offset, entry.chunk.native, entry.chunk.allocation };
		}

		const size_t mChunkSize;
		Make mMake;
		Free mFree;
		mutable std::mutex mMutex;
		std::vector<Entry> mChunks;
		uint32_t mOpen = UINT32_MAX;
	};
}
