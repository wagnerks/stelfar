#include "hotPatchModule/LinkerMap.h"

#include <charconv>
#include <fstream>

namespace SFE::HotPatch {
	namespace {
		bool space(char c) {
			return c == ' ' || c == '\t';
		}

		std::string_view word(std::string_view line, size_t& at) {
			while (at < line.size() && space(line[at])) {
				++at;
			}
			const size_t begin = at;
			while (at < line.size() && !space(line[at])) {
				++at;
			}
			return line.substr(begin, at - begin);
		}

		bool hex(std::string_view text, uint64_t& value) {
			const auto result = std::from_chars(text.data(), text.data() + text.size(), value, 16);
			return result.ec == std::errc() && result.ptr == text.data() + text.size();
		}
	}

	bool LinkerMap::read(const std::filesystem::path& path, std::string& error) {
		mEntries.clear();
		{
			std::ifstream file(path, std::ios::binary);
			if (!file) {
				error = "no linker map " + path.string() + " (the program is to be linked with /MAP)";
				return false;
			}
			file.seekg(0, std::ios::end);
			mText.resize(static_cast<size_t>(file.tellg()));
			file.seekg(0, std::ios::beg);
			file.read(mText.data(), static_cast<std::streamsize>(mText.size()));
		}

		// A symbol's line: " 0001:00002930       ?tick@@YAHXZ   0000000140003930 f   lib:object.obj" -- where it is in
		// its section, its name, its address at the preferred base, f for a function (i for one inlined somewhere), and
		// the object file it came from.
		enum class Part { Head, Publics, Statics } part = Part::Head;
		const std::string_view text(mText);
		size_t lineStart = 0;
		while (lineStart < text.size()) {
			size_t lineEnd = text.find('\n', lineStart);
			if (lineEnd == std::string_view::npos) {
				lineEnd = text.size();
			}
			std::string_view line = text.substr(lineStart, lineEnd - lineStart);
			lineStart = lineEnd + 1;
			if (!line.empty() && line.back() == '\r') {
				line.remove_suffix(1);
			}

			if (line.find("Timestamp is ") != std::string_view::npos) {
				size_t at = line.find("Timestamp is ") + 13;
				uint64_t stamp = 0;
				if (hex(word(line, at), stamp)) {
					mTimestamp = static_cast<uint32_t>(stamp);
				}
				continue;
			}
			if (const auto entry = line.find("entry point at"); entry != std::string_view::npos) {
				size_t at = entry + 14;
				const std::string_view where = word(line, at);
				uint64_t section = 0, offset = 0;
				if (where.size() == 13 && hex(where.substr(0, 4), section) && hex(where.substr(5), offset)) {
					mEntrySection = static_cast<uint16_t>(section);
					mEntryOffset = static_cast<uint32_t>(offset);
				}
				continue;
			}
			if (line.find("Publics by Value") != std::string_view::npos) {
				part = Part::Publics;
				continue;
			}
			if (line.find(" Static symbols") == 0) {
				part = Part::Statics;
				continue;
			}
			if (part == Part::Head || line.size() < 20 || line[0] != ' ' || line[5] != ':') {
				continue;
			}

			size_t at = 0;
			const std::string_view where = word(line, at);
			const std::string_view name = word(line, at);
			const std::string_view address = word(line, at);
			uint64_t section = 0, offset = 0, ignored = 0;
			if (where.size() != 13 || !hex(where.substr(0, 4), section) || !hex(where.substr(5), offset) || name.empty()
				|| !hex(address, ignored)) {
				continue;
			}
			Entry e;
			e.name = name;
			e.section = static_cast<uint16_t>(section);
			e.offset = static_cast<uint32_t>(offset);
			e.isStatic = part == Part::Statics;
			// Then the flags and the object file, which is the rest of the line.
			size_t rest = at;
			for (;;) {
				size_t probe = rest;
				const std::string_view next = word(line, probe);
				if (next == "f") {
					e.function = true;
				}
				else if (next != "i") {
					break;
				}
				rest = probe;
			}
			while (rest < line.size() && space(line[rest])) {
				++rest;
			}
			e.object = line.substr(rest);
			mEntries.push_back(e);
		}
		if (mEntries.empty()) {
			error = path.string() + " has no symbols";
			return false;
		}
		return true;
	}
}
