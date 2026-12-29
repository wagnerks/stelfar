#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace SFE {
	// A mesh's vertices in the computer's memory. Once they are on the card they are read now and then -- a finer level to
	// send, a collider to make, a mark to place -- each time in one go, and lie unread the rest: so a model's are kept
	// packed (meshoptimizer's codec, lossless, a few times smaller), and unpacked for as long as someone reads them.
	//
	// `read` gives them to go through: hold what it gives while they are read, no pointer into them outlives it. What was
	// read last stays unpacked a while (a few tens of MiB in all, VertexPacking::kKept), so reading the same ones again
	// costs nothing. `edit` gives them to write, unpacked and the mesh's own until `pack`. A copy shares what is packed.
	namespace VertexPacking {
		struct Packed {
			size_t count = 0;
			size_t stride = 0;
			std::vector<unsigned char> bytes;
		};
		std::shared_ptr<const Packed> pack(const void* vertices, size_t count, size_t stride);
		std::shared_ptr<const Packed> packed(size_t count, size_t stride, std::vector<unsigned char> bytes);
		// Unpacked, from what is kept or anew; null where the bytes are not what they say.
		std::shared_ptr<const std::vector<unsigned char>> unpack(const std::shared_ptr<const Packed>& packed);
		// The bytes kept unpacked, and how many are kept at most.
		size_t kept();
		constexpr size_t kKept = size_t{ 32 } << 20;
	}

	template<class V>
	class VertexList {
	public:
		// The vertices to go through, alive while it is.
		class Read {
		public:
			Read() = default;
			Read(const V* first, const size_t count, std::shared_ptr<const void> held) : mFirst(first), mCount(count), mHeld(std::move(held)) {}
			const V* data() const { return mFirst; }
			size_t size() const { return mCount; }
			bool empty() const { return mCount == 0; }
			const V* begin() const { return mFirst; }
			const V* end() const { return mFirst + mCount; }
			const V& operator[](const size_t i) const { return mFirst[i]; }
			const V& front() const { return mFirst[0]; }
			const V& back() const { return mFirst[mCount - 1]; }

		private:
			const V* mFirst = nullptr;
			size_t mCount = 0;
			std::shared_ptr<const void> mHeld;
		};

		VertexList() = default;
		VertexList(std::vector<V> vertices) : mLoose(std::move(vertices)) {}
		VertexList(std::shared_ptr<const VertexPacking::Packed> packed) : mPacked(std::move(packed)) {}

		size_t size() const { return mPacked ? mPacked->count : mLoose.size(); }
		bool empty() const { return size() == 0; }
		bool isPacked() const { return mPacked != nullptr; }
		// What they take in memory; packed, all of its copies together.
		size_t bytes() const { return mLoose.capacity() * sizeof(V) + (mPacked ? mPacked->bytes.capacity() : 0); }

		Read read() const {
			if (!mPacked) {
				return { mLoose.data(), mLoose.size(), {} };
			}
			const auto bytes = VertexPacking::unpack(mPacked);
			return bytes ? Read{ reinterpret_cast<const V*>(bytes->data()), mPacked->count, bytes } : Read{};
		}

		std::vector<V>& edit() {
			if (mPacked) {
				const auto all = read();
				mLoose.assign(all.begin(), all.end());
				mPacked.reset();
			}
			return mLoose;
		}

		void pack() {
			if (!mPacked && !mLoose.empty()) {
				mPacked = VertexPacking::pack(mLoose.data(), mLoose.size(), sizeof(V));
				std::vector<V>().swap(mLoose); // `= {}` would leave it its room
			}
		}
		// As packed, for a file; packed for it alone where they are not.
		std::shared_ptr<const VertexPacking::Packed> packed() const {
			return mPacked ? mPacked : VertexPacking::pack(mLoose.data(), mLoose.size(), sizeof(V));
		}

	private:
		std::vector<V> mLoose;
		std::shared_ptr<const VertexPacking::Packed> mPacked;
	};
}
