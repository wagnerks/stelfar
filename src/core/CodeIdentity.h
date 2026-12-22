#pragma once

#include <span>
#include <string>
#include <string_view>

namespace SFE::CodeIdentity {
	// The code that decides what a piece of work comes to, as built, told from all the rest of the program: what a cache
	// of that work is keyed by (BinaryCache), so that it misses once that code or a number it reads changes and not after
	// every build. The build works it out from the sources (sfe_code_identity, engine/src/CMakeLists.txt): those named and
	// what they include, a header with the .cpp of its name.
	struct Code {
		std::string_view sources;                 // a hash of them all, and of the compiler
		std::span<const std::string_view> numbers; // the groups of Params they read; ending in *, every group beginning so
	};

	// The code and the numbers it reads as they stand (Params::snapshot of its groups), as text.
	std::string of(const Code& code);
}
