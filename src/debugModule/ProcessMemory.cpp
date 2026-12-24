#include "ProcessMemory.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <fstream>
#include <string>
#endif

namespace SFE::Debug {
	ProcessMemory processMemory() {
		ProcessMemory memory;
#ifdef _WIN32
		PROCESS_MEMORY_COUNTERS_EX2 counters{};
		if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
			memory.inRam = counters.PrivateWorkingSetSize;
			memory.committed = counters.PrivateUsage;
		}
#else
		// Linux's, a line a number: "RssAnon:	  1234 kB".
		std::ifstream status("/proc/self/status");
		for (std::string name; status >> name; std::getline(status, name)) {
			if (name == "RssAnon:" || name == "VmData:") {
				uint64_t kilobytes = 0;
				status >> kilobytes;
				(name == "RssAnon:" ? memory.inRam : memory.committed) = kilobytes * 1024;
			}
		}
#endif
		return memory;
	}
}
