#pragma once

#include <cstdint>
#include <filesystem>
#include <string_view>

namespace SFE::FileContents {
	// A hash of the bytes of the file at `path` (as FileSystem::resolve finds it): for a cache's key that has to be the same
	// wherever the file lies and whenever it was written. Read and hashed once while the file stays as it was written --
	// its place, its size and its time --, by this run and by those after it: what was found is kept in
	// FileSystem::cacheRoot. A pack's hundreds of models name the same few pictures, and a scene's thousands of them would
	// be read whole at each start only to learn that nothing changed. 0 for a file not there or with nothing in it. Any
	// thread; two asking for one file at once, the second waits for the first.
	uint64_t of(std::string_view path);

	// The same, what is known kept in `known` and not in the cache's folder; for one use at a time.
	class Table {
	public:
		explicit Table(std::filesystem::path known);
		~Table();
		uint64_t of(std::string_view path);
		// How many files it has read whole.
		uint64_t read() const;

	private:
		struct Impl;
		Impl* mImpl;
	};
}
