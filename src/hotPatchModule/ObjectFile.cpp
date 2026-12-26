#include "hotPatchModule/ObjectFile.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <thread>

namespace SFE::HotPatch {
	namespace {
		// The layouts of a COFF object file (winnt.h's IMAGE_FILE_HEADER, ANON_OBJECT_HEADER_BIGOBJ, IMAGE_SECTION_HEADER,
		// IMAGE_SYMBOL(_EX), IMAGE_RELOCATION), read field by field: the file packs them.
		constexpr uint8_t kBigObjClassId[16] = { 0xc7, 0xa1, 0xba, 0xd1, 0xee, 0xba, 0xa9, 0x4b, 0xaf, 0x20, 0xfa, 0xf6, 0x6a, 0xa4, 0xdc, 0xb8 };
		constexpr uint32_t kSectionHeaderSize = 40;
		constexpr uint32_t kRelocationSize = 10;
		constexpr uint32_t kRelocationsOverflow = 0x01000000; // IMAGE_SCN_LNK_NRELOC_OVFL
		constexpr uint8_t kClassStatic = 3;
		constexpr uint8_t kClassWeakExternal = 105;

		template <typename T>
		T at(const std::vector<uint8_t>& bytes, size_t offset) {
			T value{};
			if (offset + sizeof(T) <= bytes.size()) {
				std::memcpy(&value, bytes.data() + offset, sizeof(T));
			}
			return value;
		}

		std::string shortName(const uint8_t* name) {
			return std::string(reinterpret_cast<const char*>(name), strnlen(reinterpret_cast<const char*>(name), 8));
		}

		std::string stringAt(const std::vector<uint8_t>& bytes, size_t strings, size_t stringsSize, size_t offset) {
			if (offset >= stringsSize || strings + offset >= bytes.size()) {
				return {};
			}
			const char* begin = reinterpret_cast<const char*>(bytes.data() + strings + offset);
			return std::string(begin, strnlen(begin, std::min(stringsSize, bytes.size() - strings) - offset));
		}

		// The words of a .drectve section: split at spaces, a quoted word kept whole.
		std::vector<std::string> directiveWords(const uint8_t* data, size_t size) {
			std::vector<std::string> words;
			size_t i = 0;
			if (size >= 3 && data[0] == 0xEF && data[1] == 0xBB && data[2] == 0xBF) {
				i = 3;
			}
			std::string word;
			bool quoted = false;
			for (; i < size; ++i) {
				const char c = static_cast<char>(data[i]);
				if (c == '"') {
					quoted = !quoted;
					continue;
				}
				if (!quoted && (c == ' ' || c == '\t' || c == '\0' || c == '\r' || c == '\n')) {
					if (!word.empty()) {
						words.push_back(std::move(word));
						word.clear();
					}
					continue;
				}
				word += c;
			}
			if (!word.empty()) {
				words.push_back(std::move(word));
			}
			return words;
		}
	}

	std::string_view anonymousIn(std::string_view decorated) {
		constexpr std::string_view kMark = "?A0x";
		constexpr size_t kDigits = 8;
		for (size_t at = decorated.find(kMark); at != std::string_view::npos; at = decorated.find(kMark, at + 1)) {
			const std::string_view name = decorated.substr(at, kMark.size() + kDigits);
			if (name.size() == kMark.size() + kDigits
				&& std::all_of(name.begin() + kMark.size(), name.end(), [](unsigned char c) { return std::isxdigit(c) != 0; })) {
				return name;
			}
		}
		return {};
	}

	void ObjectFile::renameAnonymous(std::string_view to) {
		if (anonymous.empty() || anonymous.size() != to.size() || anonymous == to) {
			return;
		}
		const auto rename = [&](auto& text) {
			for (auto at = text.begin(); (at = std::search(at, text.end(), anonymous.begin(), anonymous.end())) != text.end();) {
				at = std::copy(to.begin(), to.end(), at);
			}
		};
		rename(bytes);
		for (Symbol& sym : symbols) {
			rename(sym.name);
		}
		for (auto& [from, target] : alternateNames) {
			rename(from);
			rename(target);
		}
		anonymous = to;
	}

	bool ObjectFile::read(const std::filesystem::path& path, std::string& error) {
		*this = {};
		// The compiler may still hold it a moment after it says it is done.
		for (int attempt = 0; attempt < 20; ++attempt) {
			std::ifstream file(path, std::ios::binary);
			if (file) {
				file.seekg(0, std::ios::end);
				const auto size = static_cast<size_t>(file.tellg());
				file.seekg(0, std::ios::beg);
				bytes.resize(size);
				if (size > 0 && file.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size))) {
					break;
				}
				bytes.clear();
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(100));
		}
		if (bytes.size() < 20) {
			error = "cannot read " + path.string();
			return false;
		}

		const bool bigObj = at<uint16_t>(bytes, 0) == 0 && at<uint16_t>(bytes, 2) == 0xFFFF && bytes.size() >= 56
			&& std::memcmp(bytes.data() + 12, kBigObjClassId, 16) == 0;
		uint32_t sectionCount = 0;
		uint32_t symbolTable = 0;
		uint32_t symbolCount = 0;
		size_t headerSize = 0;
		if (bigObj) {
			machine = at<uint16_t>(bytes, 6);
			sectionCount = at<uint32_t>(bytes, 44);
			symbolTable = at<uint32_t>(bytes, 48);
			symbolCount = at<uint32_t>(bytes, 52);
			headerSize = 56;
		}
		else {
			machine = at<uint16_t>(bytes, 0);
			sectionCount = at<uint16_t>(bytes, 2);
			symbolTable = at<uint32_t>(bytes, 8);
			symbolCount = at<uint32_t>(bytes, 12);
			headerSize = 20 + at<uint16_t>(bytes, 16);
		}
		const size_t symbolSize = bigObj ? 20 : 18;
		if (headerSize + size_t(sectionCount) * kSectionHeaderSize > bytes.size()
			|| size_t(symbolTable) + size_t(symbolCount) * symbolSize + 4 > bytes.size()) {
			error = path.filename().string() + " is not an object file";
			return false;
		}
		const size_t strings = size_t(symbolTable) + size_t(symbolCount) * symbolSize;
		const size_t stringsSize = at<uint32_t>(bytes, strings);

		sections.resize(sectionCount);
		for (uint32_t i = 0; i < sectionCount; ++i) {
			const size_t h = headerSize + size_t(i) * kSectionHeaderSize;
			Section& s = sections[i];
			s.name = shortName(bytes.data() + h);
			if (!s.name.empty() && s.name[0] == '/') {
				s.name = stringAt(bytes, strings, stringsSize, std::strtoul(s.name.c_str() + 1, nullptr, 10));
			}
			s.size = at<uint32_t>(bytes, h + 16);
			const uint32_t raw = at<uint32_t>(bytes, h + 20);
			const uint32_t relocations = at<uint32_t>(bytes, h + 24);
			uint32_t relocationCount = at<uint16_t>(bytes, h + 32);
			s.characteristics = at<uint32_t>(bytes, h + 36);
			s.rawOffset = raw != 0 && size_t(raw) + s.size <= bytes.size() ? raw : 0;
			size_t first = relocations;
			if ((s.characteristics & kRelocationsOverflow) && relocationCount == 0xFFFF) {
				relocationCount = at<uint32_t>(bytes, relocations); // the first one holds the count, itself among them
				first += kRelocationSize;
				relocationCount = relocationCount > 0 ? relocationCount - 1 : 0;
			}
			if (first + size_t(relocationCount) * kRelocationSize > bytes.size()) {
				error = path.filename().string() + ": section " + s.name + "'s relocations run past the file";
				return false;
			}
			s.relocations.resize(relocationCount);
			for (uint32_t r = 0; r < relocationCount; ++r) {
				const size_t o = first + size_t(r) * kRelocationSize;
				s.relocations[r] = { at<uint32_t>(bytes, o), at<uint32_t>(bytes, o + 4), at<uint16_t>(bytes, o + 8) };
			}
		}

		symbols.resize(symbolCount);
		for (uint32_t i = 0; i < symbolCount; ++i) {
			const size_t o = size_t(symbolTable) + size_t(i) * symbolSize;
			Symbol& sym = symbols[i];
			if (at<uint32_t>(bytes, o) == 0) {
				sym.name = stringAt(bytes, strings, stringsSize, at<uint32_t>(bytes, o + 4));
			}
			else {
				sym.name = shortName(bytes.data() + o);
			}
			sym.value = at<uint32_t>(bytes, o + 8);
			if (bigObj) {
				sym.section = at<int32_t>(bytes, o + 12);
				sym.type = at<uint16_t>(bytes, o + 16);
				sym.storageClass = bytes[o + 18];
				sym.auxCount = bytes[o + 19];
			}
			else {
				const uint16_t section = at<uint16_t>(bytes, o + 12);
				sym.section = section == 0xFFFF ? -1 : section == 0xFFFE ? -2 : section;
				sym.type = at<uint16_t>(bytes, o + 14);
				sym.storageClass = bytes[o + 16];
				sym.auxCount = bytes[o + 17];
			}
			if (sym.auxCount > 0 && i + 1 < symbolCount) {
				const size_t a = o + symbolSize;
				if (sym.storageClass == kClassStatic && sym.section > 0 && sym.value == 0 && size_t(sym.section) <= sections.size()
					&& sections[sym.section - 1].name == sym.name) {
					// A section's definition: its COMDAT selection and, associative, the section it goes with.
					sym.sectionSymbol = true;
					Section& s = sections[sym.section - 1];
					s.comdatSelection = bytes[a + 14];
					s.associated = at<uint16_t>(bytes, a + 12) | (bigObj ? uint32_t(at<uint16_t>(bytes, a + 16)) << 16 : 0u);
				}
				else if (sym.storageClass == kClassWeakExternal) {
					sym.weakDefault = at<uint32_t>(bytes, a);
				}
			}
			if (anonymous.empty()) {
				anonymous = anonymousIn(sym.name);
			}
			for (uint32_t k = 1; k <= sym.auxCount && i + k < symbolCount; ++k) {
				symbols[i + k].aux = true;
			}
			i += sym.auxCount;
		}

		// The directives: only /alternatename changes what a symbol resolves to; the rest (/DEFAULTLIB, /FAILIFMISMATCH,
		// /INCLUDE) the program's own link already did.
		for (const Section& s : sections) {
			if (s.name != ".drectve" || !s.rawOffset) {
				continue;
			}
			for (const std::string& word : directiveWords(data(s), s.size)) {
				if (word.size() < 15 || (word[0] != '/' && word[0] != '-')) {
					continue;
				}
				std::string key = word.substr(1, 14);
				std::transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (key != "alternatename:") {
					continue;
				}
				const std::string pair = word.substr(15);
				const auto eq = pair.find('=');
				if (eq != std::string::npos) {
					alternateNames.emplace_back(pair.substr(0, eq), pair.substr(eq + 1));
				}
			}
		}
		return true;
	}
}
