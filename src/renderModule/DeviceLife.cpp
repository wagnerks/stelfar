#include "renderModule/DeviceLife.h"

#include <algorithm>
#include <chrono>
#include <map>
#include <mutex>

#include "core/Engine.h"
#include "logsModule/logger.h"
#include "rhi/RhiSwitch.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <psapi.h>
#endif

namespace SFE::Render::DeviceLife {
	namespace {
		struct Part {
			uint64_t id = 0;
			std::string name;
			Layer layer = Layer::Assets;
			std::function<void()> end;
			std::function<void()> begin;
		};

		struct Parts {
			std::recursive_mutex mutex;
			std::vector<Part> list; // in the order joined
			uint64_t next = 1;
			bool ended = false;
			std::map<std::string, Cost> costs; // by part's name: a part made anew by another joins again under its name
		};


		// Never let go of: a part kept by a static leaves as the process ends, after this file's statics may have gone.
		Parts& parts() {
			static auto* all = new Parts;
			return *all;
		}

		// The process's private memory, in bytes; 0 where it cannot be read.
		int64_t privateBytes() {
#ifdef _WIN32
			PROCESS_MEMORY_COUNTERS_EX counters{};
			if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
				return static_cast<int64_t>(counters.PrivateUsage);
			}
#endif
			return 0;
		}

		// Runs `call`, booking its time and the private memory it left behind as the part's end or begin.
		void measured(const std::string& name, const bool begin, const std::function<void()>& call) {
			const int64_t before = privateBytes();
			const auto start = std::chrono::steady_clock::now();
			call();
			const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
			const int64_t bytes = privateBytes() - before;
			auto& all = parts();
			std::lock_guard lock(all.mutex);
			auto& cost = all.costs[name];
			cost.name = name;
			(begin ? cost.beginSeconds : cost.endSeconds) = seconds;
			(begin ? cost.beginBytes : cost.endBytes) = bytes;
			cost.bytesSoFar += bytes;
			if (begin) {
				++cost.changes;
			}
		}

		// The parts in the order they begin: by layer, then as joined.
		std::vector<Part> ordered() {
			auto& all = parts();
			std::lock_guard lock(all.mutex);
			auto list = all.list;
			std::stable_sort(list.begin(), list.end(), [](const Part& a, const Part& b) { return a.layer < b.layer; });
			return list;
		}

		bool stillJoined(const uint64_t id) {
			auto& all = parts();
			std::lock_guard lock(all.mutex);
			return std::any_of(all.list.begin(), all.list.end(), [id](const Part& part) { return part.id == id; });
		}
	}

	uint64_t join(std::string name, const Layer layer, std::function<void()> end, std::function<void()> begin) {
		auto& all = parts();
		std::lock_guard lock(all.mutex);
		const uint64_t id = all.next++;
		all.list.push_back({ id, std::move(name), layer, std::move(end), std::move(begin) });
		return id;
	}

	void leave(const uint64_t id) {
		if (id == 0) {
			return;
		}
		auto& all = parts();
		std::lock_guard lock(all.mutex);
		std::erase_if(all.list, [id](const Part& part) { return part.id == id; });
	}

	// Each part's call made on a copy of the list: a part may make or let go of another as it ends or begins (a pass
	// made again joins the renderer's), and one gone meanwhile is not called.
	void endAll() {
		auto list = ordered();
		parts().ended = true;
		for (auto it = list.rbegin(); it != list.rend(); ++it) {
			if (it->end && stillJoined(it->id)) {
				LogsModule::Logger::LOG_INFO("device: %s lets go", it->name.c_str());
				measured(it->name, false, it->end);
			}
		}
	}

	void beginAll() {
		auto list = ordered();
		parts().ended = false;
		// What each part makes is booked as its: one it then keeps through the next change is named by it there.
		auto* book = dynamic_cast<RhiSwitch*>(Engine::instance()->rhi());
		for (const auto& part : list) {
			if (part.begin && stillJoined(part.id)) {
				LogsModule::Logger::LOG_INFO("device: %s made again", part.name.c_str());
				if (book) {
					book->makingFor(part.name);
				}
				measured(part.name, true, part.begin);
			}
		}
		if (book) {
			book->makingFor({});
		}
	}

	bool ended() {
		return parts().ended;
	}

	std::vector<Cost> costs() {
		std::vector<Cost> out;
		for (const auto& part : ordered()) {
			auto& all = parts();
			std::lock_guard lock(all.mutex);
			if (const auto it = all.costs.find(part.name); it != all.costs.end()) {
				out.push_back(it->second);
			}
		}
		return out;
	}

	std::vector<std::string> names() {
		std::vector<std::string> out;
		for (const auto& part : ordered()) {
			out.push_back(part.name);
		}
		return out;
	}
}
