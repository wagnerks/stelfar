#include "ShaderBase.h"
#include "ShaderReloads.h"

#include "core/FileSystem.h"
#include "renderModule/PixelCost.h"

#include <atomic>
#include <filesystem>
#include <regex>
#include <string_view>
#include <unordered_set>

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

	std::string loadResolved(const std::filesystem::path& path, std::unordered_set<std::string>& seen) {
		const auto key = path.lexically_normal().generic_string();
		if (!seen.insert(key).second) {
			return {};
		}

		std::string code;
		SFE::FileSystem::readFile(path.generic_string(), code);
		if (code.empty()) {
			return {};
		}

		static const std::regex includeRe(R"-(^\s*#include\s+"([^"]+)")-");
		std::string out;
		out.reserve(code.size() + 256);
		const auto dir = path.parent_path();
		std::string_view rest = code;
		while (!rest.empty()) {
			const auto nl = rest.find('\n');
			const auto line = std::string(rest.substr(0, nl == std::string_view::npos ? rest.size() : nl + 1));
			rest = nl == std::string_view::npos ? std::string_view{} : rest.substr(nl + 1);

			std::smatch m;
			if (std::regex_search(line, m, includeRe)) {
				out += loadResolved(includedFile(m[1].str(), dir), seen);
			}
			else {
				out += line;
			}
		}
		return out;
	}
}

// A path may name a variant of its file after '?': "shaders/x.fs?SFE_ROUND=1&SOME_FLAG", each NAME=VALUE (a NAME alone
// is 1) a #define put in right after the file's #version line, so one file compiles to several programs (a material
// drawn in rounds, GeometryPass). The path with its variant is the module's name: each variant is a module of its own,
// and read again by it on reloadShaders.
std::string ShaderBase::loadShaderCode(std::string_view path) {
	const auto query = path.find('?');
	std::unordered_set<std::string> seen;
	auto code = loadResolved(SFE::FileSystem::resolve(path.substr(0, query)), seen);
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
