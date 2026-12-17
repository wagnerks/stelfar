#pragma once

#include <string>

namespace Json {
	class Value;
}

// The running program's code patched as it is rebuilt (Patcher.h), as the engine offers it: the application says how its
// object files are rebuilt (EngineConfig::hotPatchBuild); "build" runs that and patches in what it rebuilt, "scan"
// patches in what something else rebuilt, and with "watch" on (Params, group "Hot patch") each rebuild is patched in as
// it lands. The reading, the building and the linking are on a thread of their own; a patch goes in at the start of a
// frame (frame()), on the main thread, before any system runs.
namespace SFE::HotPatch {
	struct Settings {
		// The command, run by cmd.exe, that rebuilds the object files the program is made of -- its libraries', not the
		// program itself, which is in use while it runs. Empty: no "build", only what something else rebuilt.
		std::string build;
	};
	// Once, on the main thread, before the first frame. Adds its window to the debug UI ("Hot patch"), and hears the
	// action hot_patch (Ctrl+Alt+F11 unless the controls' file says otherwise), which asks for "build" (or "scan", no
	// build command named).
	void configure(const Settings& settings);
	// The main thread, each frame: a patch ready is put in.
	void frame();
	void shutdown();

	// The bridge command "hotPatch".
	const char* commandHelp();
	std::string command(const Json::Value& args);
}
