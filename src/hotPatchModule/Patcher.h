#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace SFE::HotPatch {
	// What a patch did, or why not, for a person to read.
	struct Report {
		bool ok = true;
		std::vector<std::string> errors;
		std::vector<std::string> warnings;
		std::vector<std::string> changed; // functions whose code is new, by their plain names
		int redirected = 0;   // functions of the program that now jump to new code
		int kept = 0;         // statics of the program the new code goes on using, values and all
		int added = 0;        // statics the new code brings with it
		int initialised = 0;  // dynamic initialisers run for those
		int skipped = 0;      // header functions whose code came out the same, left as they were
		double prepareMs = 0.0, applyMs = 0.0;

		void error(std::string text) { ok = false; errors.push_back(std::move(text)); }
	};

	// A patch linked and not yet put in; let go of, its memory is freed. Once put in, the program keeps it.
	struct Patch;
	struct PatchDeleter {
		void operator()(Patch* patch) const;
	};
	using PatchPtr = std::unique_ptr<Patch, PatchDeleter>;

	// Puts new code into the running program from its object files as the compiler rebuilt them: links them into new
	// memory beside the program -- against the program's own symbols, its linker map (LinkerMap.h) saying where each is --
	// and makes every function of the program they have a new body of jump to it. Their statics stay the program's, so
	// what they hold carries on; a static the program did not have is new, its initialiser run. Exceptions unwind through
	// the new code (its unwind data is registered), its thread-locals are the program's.
	//
	// What it cannot change: the layout of a type (members added, removed or reordered -- the objects already made keep
	// the old one; restart), a thread_local the program did not have, a new object file. blink's linker (ObjectFile.h),
	// reworked: externals, statics and a function's earlier patches all kept, relocations' addends, jumps of 5 bytes
	// written only where no thread is, thread-locals' offsets, unwind data, initialisers.
	//
	// Windows on x64, with a program linked /MAP and either /INCREMENTAL or /OPT:NOREF,NOICF (no function folded into
	// another's body).
	class Patcher {
	public:
		struct Module {
			std::filesystem::path object;
			std::filesystem::path library; // the library it went into on its way to the program; empty: none
			std::string key;               // as the map names it: "library:object.obj"
		};

		Patcher();
		~Patcher();
		Patcher(const Patcher&) = delete;
		Patcher& operator=(const Patcher&) = delete;

		// Reads what the running program is made of: its sections, its debug database's object files, its map.
		bool open(std::string& error);
		bool isOpen() const;
		const std::vector<Module>& modules() const;

		// An object file rebuilt: where it is now, and which of the program's it is a new build of (modules(); -1: the
		// one at that very path, as a build writes it).
		struct Rebuilt {
			std::filesystem::path object;
			int module = -1;
		};
		// Links these object files into new memory, nothing of the program touched yet; null, with the report saying
		// why, if they cannot be.
		PatchPtr prepare(const std::vector<Rebuilt>& objects, Report& report);

		// Puts a prepared patch in: the other threads held a moment while the jumps are written, then the initialisers
		// of the new statics run on this thread. Busy, nothing done: another thread was at the start of a function to be
		// patched -- try again a moment later.
		enum class Applied { Done, Busy };
		Applied apply(Patch& patch, Report& report);

	private:
		struct State;
		std::unique_ptr<State> mState;
	};
}
