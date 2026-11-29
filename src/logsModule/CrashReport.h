#pragma once

#include <cstdint>

namespace SFE::LogsModule {
	// Catches what kills the process -- an exception nothing caught (an access violation, a stack overflow, a throw
	// nobody catches), abort() (std::terminate, a pure virtual call, an ecss wait gone stuck), a bad argument to the C
	// runtime -- and leaves a report in <exe>/crashes: what happened, the crashed thread's stack with files and lines,
	// and the last lines logged. A fast fail (a stack buffer overrun, a corrupt heap) ends the process before anything
	// in it can run, and is left to Windows Error Reporting. Windows only: install() does nothing elsewhere.
	struct CrashReport {
		// Once, first thing in main.
		static void install();
		// A line just logged: the last ones go into the report.
		static void remember(const char* line);

		// Code no module holds (a hot patch's: hotPatchModule) named in the report's stack: `namer` tells the function at
		// an address, its name and start, or false. It runs on the report's thread with the process crashed: it reads
		// only what was made before, takes no lock and allocates nothing.
		using CodeNamer = bool (*)(uintptr_t address, const char** name, uintptr_t* start);
		static void nameCode(CodeNamer namer);
	};
}
