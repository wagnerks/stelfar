#pragma once

#include <string>

namespace Json {
	class Value;
}

// Who holds the computer's memory: what is taken from the process's heaps, by whoever, `new` and malloc, the driver and
// the libraries, counted by the place that asked for it while it is held. Only in a game started with
// SFE_ALLOCATION_TRACE=1 in its environment: each allocation costs a look at a table then. Any other tells the heaps alone.
namespace SFE::AllocationTrace {
	std::string commandHelp();
	std::string command(const Json::Value& args);
}
