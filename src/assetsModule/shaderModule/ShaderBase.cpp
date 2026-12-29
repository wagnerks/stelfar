#include "ShaderBase.h"
#include "ShaderReloads.h"

#include "core/FileSystem.h"
#include "renderModule/PixelCost.h"

#include <algorithm>
#include <atomic>
#include <filesystem>
#include <string_view>
#include <unordered_map>
#include <vector>

using namespace SFE::ShaderModule;

namespace {
	std::atomic<uint32_t> gShaderReloads{ 0 };
}

uint32_t SFE::ShaderModule::shaderReloads() {
	return gShaderReloads.load(std::memory_order_relaxed);
}

void SFE::ShaderModule::countShaderReload() {
	gShaderReloads.fetch_add(1, std::memory_order_relaxed);
}

namespace {
	// The file an #include names. A relative one is looked up as every other asset is -- under shaders/ in the
	// application's content first, then among the engine's own -- and beside the including file only when neither has
	// it. So an application stands in for an engine include by putting a file of that name in its own shaders, and every
	// includer of one name gets the one file, an engine shader as much as the application's.
	std::filesystem::path includedFile(const std::filesystem::path& inc, const std::filesystem::path& includerDir) {
		if (inc.is_absolute()) {
			return inc;
		}
		std::error_code ec;
		auto found = SFE::FileSystem::resolve((std::filesystem::path("shaders") / inc).generic_string());
		if (std::filesystem::exists(found, ec)) {
			return found;
		}
		auto beside = includerDir / inc;
		return std::filesystem::exists(beside, ec) ? beside : found;
	}

	// A shader's text with its includes in, as a C preprocessor takes them: each #include is the file's text wherever it
	// stands, inside a guard of its own (SFE_INCLUDED_n, n the file's in this shader), so the preprocessor takes a file at
	// its first include that is not left out by an #if round it -- a file included only in one variant (#ifdef X #include)
	// leaves it to the includes after for the rest. One that includes itself, through others or not, is cut there.
	struct Inlined {
		std::unordered_map<std::string, std::string> files; // read once a shader
		std::unordered_map<std::string, size_t> guards;
		std::vector<std::string> open;                      // the files being inlined, the outermost first
	};

	// The name a line includes, `#include "name"` with blanks before it and after the word; empty for any other line.
	std::string_view includeOf(std::string_view line) {
		constexpr std::string_view kBlanks = " \t\r\n\f\v";
		constexpr std::string_view kInclude = "#include";
		line.remove_prefix((std::min)(line.find_first_not_of(kBlanks), line.size()));
		if (!line.starts_with(kInclude)) {
			return {};
		}
		line.remove_prefix(kInclude.size());
		const auto open = line.find_first_not_of(kBlanks);
		if (open == 0 || open == std::string_view::npos || line[open] != '"') {
			return {};
		}
		const auto name = line.substr(open + 1);
		const auto close = name.find('"');
		return close == std::string_view::npos ? std::string_view{} : name.substr(0, close);
	}

	std::string loadResolved(const std::filesystem::path& path, Inlined& inlined) {
		const auto key = path.lexically_normal().generic_string();
		if (std::find(inlined.open.begin(), inlined.open.end(), key) != inlined.open.end()) {
			return {};
		}
		auto [cached, fresh] = inlined.files.try_emplace(key);
		if (fresh) {
			SFE::FileSystem::readFile(path.generic_string(), cached->second);
		}
		const std::string code = cached->second;
		if (code.empty()) {
			return {};
		}
		inlined.open.push_back(key);

		std::string out;
		out.reserve(code.size() + 256);
		const auto dir = path.parent_path();
		std::string_view rest = code;
		while (!rest.empty()) {
			const auto nl = rest.find('\n');
			const auto line = rest.substr(0, nl == std::string_view::npos ? rest.size() : nl + 1);
			rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);

			if (const auto name = includeOf(line); !name.empty()) {
				const auto file = includedFile(name, dir);
				const auto guard = "SFE_INCLUDED_" + std::to_string(inlined.guards.try_emplace(file.lexically_normal().generic_string(),
					inlined.guards.size()).first->second);
				auto text = loadResolved(file, inlined);
				if (!text.empty()) {
					if (text.back() != '\n') {
						text += '\n';
					}
					out += "#ifndef " + guard + "\n#define " + guard + "\n" + text + "#endif\n";
				}
			}
			else {
				out += line;
			}
		}
		inlined.open.pop_back();
		return out;
	}
}

// A path may name a variant of its file after '?': "shaders/x.fs?SFE_ROUND=1&SOME_FLAG", each NAME=VALUE (a NAME alone
// is 1) a #define put in right after the file's #version line, so one file compiles to several programs (a material
// drawn in rounds, GeometryPass). The path with its variant is the module's name: each variant is a module of its own,
// and read again by it on reloadShaders.
std::string ShaderBase::loadShaderCode(std::string_view path) {
	const auto query = path.find('?');
	Inlined inlined;
	auto code = loadResolved(SFE::FileSystem::resolve(path.substr(0, query)), inlined);
	if (query == std::string_view::npos || code.empty()) {
		return SFE::Render::instrumentPixelCost(path, std::move(code));
	}
	std::string defines;
	std::string_view rest = path.substr(query + 1);
	while (!rest.empty()) {
		const auto amp = rest.find('&');
		const auto item = rest.substr(0, amp);
		rest = amp == std::string_view::npos ? std::string_view{} : rest.substr(amp + 1);
		if (item.empty()) {
			continue;
		}
		const auto eq = item.find('=');
		defines += "#define ";
		defines += item.substr(0, eq);
		defines += ' ';
		defines += eq == std::string_view::npos ? std::string_view("1") : item.substr(eq + 1);
		defines += '\n';
	}
	// After the #version line, which has to come first; at the top of a file without one.
	size_t at = 0;
	for (size_t line = 0; line < code.size();) {
		const auto end = code.find('\n', line);
		const auto first = code.find_first_not_of(" \t", line);
		if (first != std::string::npos && code.compare(first, 8, "#version") == 0) {
			at = end == std::string::npos ? code.size() : end + 1;
			break;
		}
		if (end == std::string::npos) {
			break;
		}
		line = end + 1;
	}
	if (at == code.size() && (code.empty() || code.back() != '\n')) {
		code += '\n';
		at = code.size();
	}
	code.insert(at, defines);
	// Timed for the pixel cost view while it is on (Render::PixelCost).
	return SFE::Render::instrumentPixelCost(path, std::move(code));
}
