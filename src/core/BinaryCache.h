#pragma once

#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace SFE::BinaryCache {
	// What was slow to build and is the same every run for the same inputs, kept in FileSystem::cacheRoot: cache/ under the
	// application's root, or one several of its checkouts share.
	// A file is named by a hash of everything it was built from, so changed inputs just miss; a change to the code that
	// builds it needs that code's own version bumped into the hash, or that code's identity in it (CodeIdentity.h).

	uint64_t hash(std::string_view text, uint64_t seed = 14695981039346656037ull);
	// <name>_<key hex>.bin in FileSystem::cacheRoot().
	std::string path(std::string_view name, uint64_t key);
	// Every file of `name` (cache/<name>_*.bin) but the `many` last made or used taken away: what keys that have moved on
	// (a build after another) left. Not down to one: several programs may keep theirs in one folder by turns, and each
	// would take away the others'.
	void keepNewest(std::string_view name, size_t many);
	// A kept file that was read, counted by keepNewest as of now.
	void used(const std::string& path);
	// Every file no run has read for `days` taken away, of any name: what was made from inputs that have changed since is
	// never asked for again, and nothing else would tell. A read file is marked (Reader) once a day at most. From the first
	// call on a folder its files count as read that day: those before it were not marked. How many bytes went.
	uint64_t dropUnused(float days);

	class Writer {
	public:
		// Writes to a temporary file; commit() moves it into place, so a run killed halfway leaves no torn cache.
		explicit Writer(std::string path);
		~Writer();

		template<class T> requires std::is_trivially_copyable_v<T>
		void value(const T& v) { mOut.write(static_cast<const char*>(static_cast<const void*>(&v)), sizeof(T)); }
		template<class T> requires std::is_trivially_copyable_v<T>
		void vector(const std::vector<T>& v) {
			value(static_cast<uint64_t>(v.size()));
			mOut.write(static_cast<const char*>(static_cast<const void*>(v.data())), static_cast<std::streamsize>(v.size() * sizeof(T)));
		}
		void text(std::string_view s) {
			value(static_cast<uint64_t>(s.size()));
			mOut.write(s.data(), static_cast<std::streamsize>(s.size()));
		}
		bool commit();

	private:
		std::string mPath;
		std::string mTemp;
		std::ofstream mOut;
		bool mCommitted = false;
	};

	class Reader {
	public:
		explicit Reader(const std::string& path);

		// False once anything was missing or short; whatever was read by then is not to be used.
		explicit operator bool() const { return mOk; }
		// What was read makes no sense to the caller: false from here on, as if it were short.
		void fail() { mOk = false; }

		template<class T> requires std::is_trivially_copyable_v<T>
		void value(T& v) { read(&v, sizeof(T)); }
		template<class T> requires std::is_trivially_copyable_v<T>
		void vector(std::vector<T>& v) {
			uint64_t size = 0;
			value(size);
			if (!mOk || size > mRemaining / sizeof(T)) {
				mOk = false;
				return;
			}
			v.resize(static_cast<size_t>(size));
			read(v.data(), v.size() * sizeof(T));
		}
		void text(std::string& s) {
			uint64_t size = 0;
			value(size);
			if (!mOk || size > mRemaining) {
				mOk = false;
				return;
			}
			s.resize(static_cast<size_t>(size));
			read(s.data(), s.size());
		}
		// A vector of elements `elementSize` bytes each passed over unread; its element count returned.
		uint64_t skipVector(size_t elementSize);

	private:
		void read(void* data, size_t bytes);

		std::ifstream mIn;
		uint64_t mRemaining = 0;
		bool mOk = false;
	};
}
