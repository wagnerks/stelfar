#pragma once

#include <cstdint>
#include <cstring>
#include <type_traits>
#include <vector>

namespace SFE {
	// A 64-bit hash of bytes, eight at a time: a cache's key over everything a result was made from (a million vertices of a
	// hundred bytes each are hashed in a few tens of milliseconds) and a file's check over what it holds. The same bytes
	// fed in the same pieces give the same hash on every run and machine.
	class ContentHash {
	public:
		void word(const uint64_t w) {
			mHash ^= w * 0x9E3779B97F4A7C15ull;
			mHash = ((mHash << 31) | (mHash >> 33)) * 0xC2B2AE3D27D4EB4Full;
		}
		void bytes(const void* data, const size_t size) {
			const auto* at = static_cast<const unsigned char*>(data);
			size_t left = size;
			for (; left >= 8; left -= 8, at += 8) {
				uint64_t w = 0;
				std::memcpy(&w, at, 8);
				word(w);
			}
			uint64_t tail = 0;
			if (left) {
				std::memcpy(&tail, at, left);
			}
			word(tail);
			word(size);
		}
		template<class T> requires std::is_trivially_copyable_v<T>
		void vector(const std::vector<T>& v) { bytes(v.data(), v.size() * sizeof(T)); }
		template<class T> requires std::is_trivially_copyable_v<T>
		void value(const T& v) { bytes(&v, sizeof(T)); }
		uint64_t result() const {
			uint64_t h = mHash;
			h ^= h >> 33;
			h *= 0xFF51AFD7ED558CCDull;
			h ^= h >> 33;
			return h;
		}

	private:
		uint64_t mHash = 0x27D4EB2F165667C5ull;
	};
}
