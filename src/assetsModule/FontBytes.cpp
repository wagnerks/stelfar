#include "FontBytes.h"

#include <fstream>
#include <iterator>

#include "imgui.h"
#include "core/FileSystem.h"

namespace SFE::Fonts {
	std::string bytes(const std::string_view path) {
		if (path == kBuiltIn) {
			// ImGui keeps its default font compressed in its code; an atlas of its own takes it in, and the bytes it holds
			// once it has are the font's file.
			static const std::string builtIn = [] {
				ImFontAtlas atlas;
				atlas.AddFontDefault();
				const auto& config = atlas.ConfigData[0];
				return std::string(static_cast<const char*>(config.FontData), static_cast<size_t>(config.FontDataSize));
			}();
			return builtIn;
		}
		std::ifstream in(FileSystem::resolve(path), std::ios::binary);
		return { std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
	}
}
