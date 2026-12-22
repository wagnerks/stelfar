#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace SFE::HotPatch {
	// The map the linker writes beside a program (/MAP): where every symbol of it went, its externals ("Publics by Value")
	// and those of each object file's own ("Static symbols": file statics, functions in an anonymous namespace, the
	// guards of function-local statics, ...), by their decorated names, as the object files name them. The debug
	// database keeps its file statics by their plain names and the guards not at all, so a patch takes them from here.
	class LinkerMap {
	public:
		struct Entry {
			std::string_view name;
			std::string_view object; // "library:object.obj", or "object.obj" linked by itself
			uint16_t section = 0;    // 1-based, the program's
			uint32_t offset = 0;
			bool function = false;
			bool isStatic = false;
		};

		bool read(const std::filesystem::path& path, std::string& error);
		// The link's time stamp, which the program's header carries too -- the first link's: an incremental one writes
		// the map again but leaves the stamp.
		uint32_t timestamp() const { return mTimestamp; }
		// Where the program starts: section (1-based) and offset.
		uint16_t entrySection() const { return mEntrySection; }
		uint32_t entryOffset() const { return mEntryOffset; }
		const std::vector<Entry>& entries() const { return mEntries; }
		// The entries let go of once read into tables; the names they point into stay.
		void dropEntries() { mEntries = {}; }

	private:
		std::string mText; // the file, which the entries' names point into
		std::vector<Entry> mEntries;
		uint32_t mTimestamp = 0;
		uint16_t mEntrySection = 0;
		uint32_t mEntryOffset = 0;
	};
}
