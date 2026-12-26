#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

// The object files, debug database and linker map a hot patch is linked from. The reading of object files and debug
// databases is blink's (github.com/crosire/blink, BSD-2-Clause, Patrick Mours; its licence in LICENSE-blink.md here),
// reworked for the patcher (Patcher.h).
namespace SFE::HotPatch {
	// The name the compiler gives a file's anonymous namespace, in a decorated name: `?A0x` and eight digits, worked out from
	// where the file lay when it was compiled. Empty: `decorated` has none.
	std::string_view anonymousIn(std::string_view decorated);

	// A COFF object file as the compiler writes it (.obj, plain or /bigobj), read whole: its sections with their bytes and
	// relocations, its symbols, and the linker directives a patch needs (/alternatename).
	struct ObjectFile {
		struct Relocation {
			uint32_t offset = 0; // into the section
			uint32_t symbol = 0; // index in the symbol table
			uint16_t type = 0;   // IMAGE_REL_AMD64_*
		};
		struct Section {
			std::string name;
			uint32_t characteristics = 0;
			uint32_t size = 0;      // the bytes it takes, its raw data's or, uninitialised, its own
			uint32_t rawOffset = 0; // into `bytes`; 0: none (uninitialised data)
			std::vector<Relocation> relocations;
			uint8_t comdatSelection = 0; // IMAGE_COMDAT_SELECT_*; 0: not a COMDAT
			uint32_t associated = 0;     // the section an associative COMDAT goes with, 1-based
		};
		struct Symbol {
			std::string name;
			uint32_t value = 0;
			int32_t section = 0; // 1-based; 0 undefined (or common), -1 absolute, -2 debug
			uint16_t type = 0;
			uint8_t storageClass = 0;
			uint8_t auxCount = 0;
			uint32_t weakDefault = 0; // a weak external's symbol to fall back to
			bool sectionSymbol = false; // the symbol naming its section's start (and carrying its COMDAT record)
			bool aux = false;           // an auxiliary record, not a symbol

			bool isFunction() const { return ((type >> 4) & 3) == 2; } // IMAGE_SYM_DTYPE_FUNCTION
		};

		uint16_t machine = 0;
		std::vector<uint8_t> bytes;
		std::vector<Section> sections;
		std::vector<Symbol> symbols; // by their index in the table
		std::vector<std::pair<std::string, std::string>> alternateNames; // /alternatename:from=to
		std::string anonymous; // its anonymous namespace's name (anonymousIn), one a file; empty: it has none

		bool read(const std::filesystem::path& path, std::string& error);
		// Its anonymous namespace given another name, as if the file had been compiled elsewhere: in its symbols' names, and in
		// its data, where a type's name says which type it is (an exception's caught, a dynamic_cast's, typeid's).
		void renameAnonymous(std::string_view to);
		const uint8_t* data(const Section& section) const { return section.rawOffset ? bytes.data() + section.rawOffset : nullptr; }
	};
}
