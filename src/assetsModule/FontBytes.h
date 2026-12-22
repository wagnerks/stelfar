#pragma once

#include <string>
#include <string_view>

namespace SFE::Fonts {
	// The engine's own font, carried in its code: ImGui's ProggyClean, a plain pixel font. Named where a font's file would
	// be, wherever a font is asked for by its path (Render::FontsRegistry, SdfFont); the application's own fonts are its
	// content's.
	inline constexpr const char* kBuiltIn = "builtin/ProggyClean.ttf";
	// A font's bytes: kBuiltIn's from the code, any other the file at `path` as content paths go (FileSystem::resolve);
	// empty where there is none. Any thread.
	std::string bytes(std::string_view path);
}
