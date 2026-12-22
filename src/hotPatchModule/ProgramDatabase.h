#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace SFE::HotPatch {
	// A program's debug database (.pdb, a Microsoft multi-stream file), read as far as a patch needs it: whose it is, and
	// the object files the program was linked from. blink's msf_reader and pdb_reader (ObjectFile.h).
	class ProgramDatabase {
	public:
		struct Module {
			std::filesystem::path object;  // the object file, as the linker was given it
			std::filesystem::path library; // the library it came out of; empty if given by itself
		};

		bool open(const std::filesystem::path& path, std::string& error);
		// The GUID the program's debug directory names its database by.
		const std::array<uint8_t, 16>& guid() const { return mGuid; }
		std::vector<Module> modules();

	private:
		std::vector<char> stream(size_t index);

		std::ifstream mFile;
		uint32_t mPageSize = 0;
		struct Stream {
			uint32_t size = 0;
			std::vector<uint32_t> pages;
		};
		std::vector<Stream> mStreams;
		std::array<uint8_t, 16> mGuid{};
	};
}
