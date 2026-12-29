#include "LoadTrace.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>
#ifndef _MSC_VER
#include <cxxabi.h>
#endif

#include "Engine.h"
#include "FileSystem.h"
#include "LoadProgress.h"
#include "debugModule/Profiler.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"

namespace SFE {
	namespace {
		struct Gathered {
			std::mutex guard;
			std::unordered_map<std::string, double> seconds;
			std::unordered_map<std::string, int> times;   // how many stages carried the name
			std::unordered_map<std::string, long long> counts;
			std::chrono::steady_clock::time_point began = std::chrono::steady_clock::now();
			bool on = true;
		};

		Gathered& gathered() {
			static Gathered one;
			return one;
		}

		// Times under this are noise beside a load of seconds, and a table of them hides what matters.
		constexpr double kWorthShowing = 0.002;

		// With SFE_LOAD_BREADCRUMBS naming a file, every stage writes "begin <name>" to it as it starts, the file closed
		// again at once: a load that hangs or dies leaves the last stage it began as the file's last line, where the
		// table, printed only at the end, is never written. The variable is read once; without it nothing is written.
		void leaveBreadcrumb(const std::string& name) {
			static const std::string path = [] {
				const char* named = std::getenv("SFE_LOAD_BREADCRUMBS");
				return named ? std::string(named) : std::string();
			}();
			if (path.empty()) {
				return;
			}
			// Stages may begin on more than one thread.
			static std::mutex guard;
			std::lock_guard lock(guard);
			if (FILE* file = std::fopen(path.c_str(), "a")) {
				std::fprintf(file, "begin %s\n", name.c_str());
				std::fclose(file);
			}
		}

		bool onMainThread() {
			return Singleton<Engine>::isAlive() && Engine::isMainThread();
		}

		// The window kept answering as a stage of a load on the main thread begins and ends (LoadProgress::keepAlive).
		void pumpWindow() {
			if (onMainThread()) {
				LoadProgress::keepAlive();
			}
		}
	}

	LoadTrace::Step::Step(std::string name) : mName(std::move(name)) {
		if (onMainThread()) {
			LoadProgress::stageBegan(mName);
		}
		pumpWindow();
		leaveBreadcrumb(mName);
		// Taken after the breadcrumb, so writing it is not timed as part of the stage.
		mStart = std::chrono::steady_clock::now();
	}

	LoadTrace::Step::~Step() {
		const std::chrono::duration<double> spent = std::chrono::steady_clock::now() - mStart;
		add(mName, spent.count());
		if (onMainThread()) {
			LoadProgress::stageEnded(mName);
		}
		pumpWindow();
	}

	LoadTrace::InFrame::InFrame(const std::string_view what) {
		const bool frames = Tasks::is(Tasks::Thread::Main) || Tasks::is(Tasks::Thread::Render);
		if (frames && !what.empty() && !LoadProgress::on()) {
			mWhat = what;
			mBegan = Debug::Profiler::now();
		}
	}

	LoadTrace::InFrame::~InFrame() {
		if (mWhat.empty()) {
			return;
		}
		const auto ended = Debug::Profiler::now();
		Debug::Profiler::zone(Debug::Profiler::intern("Read in the frame: " + mWhat.substr(mWhat.find_last_of('/') + 1)), mBegan, ended);
		const std::chrono::duration<double, std::milli> took{ std::chrono::steady_clock::duration(ended - mBegan) };
		LogsModule::Logger::LOG_INFO("Read in the frame, %.1f ms: %s", took.count(), mWhat.c_str());
	}

	void LoadTrace::add(std::string_view name, double seconds) {
		auto& all = gathered();
		if (!all.on) {
			return;
		}
		std::lock_guard lock(all.guard);
		const std::string key(name);
		all.seconds[key] += seconds;
		++all.times[key];
	}

	void LoadTrace::count(std::string_view name, long long many) {
		auto& all = gathered();
		if (!all.on) {
			return;
		}
		std::lock_guard lock(all.guard);
		all.counts[std::string(name)] += many;
	}

	std::string LoadTrace::plainName(std::string_view typeName) {
#ifndef _MSC_VER
		// GCC and Clang give it mangled.
		int failed = 0;
		const std::unique_ptr<char, decltype(&std::free)> whole(abi::__cxa_demangle(std::string(typeName).c_str(), nullptr, nullptr, &failed), &std::free);
		if (whole) {
			typeName = whole.get();
		}
#endif
		const auto last = typeName.rfind("::");
		if (last != std::string_view::npos) {
			return std::string(typeName.substr(last + 2));
		}
		const auto space = typeName.rfind(' ');   // msvc writes "class Foo"
		return std::string(space == std::string_view::npos ? typeName : typeName.substr(space + 1));
	}

	void LoadTrace::report(std::string_view what) {
		LoadProgress::end(what);
		auto& all = gathered();
		std::vector<std::pair<std::string, double>> rows;
		std::vector<std::pair<std::string, long long>> counted;
		double whole = 0.0;
		std::unordered_map<std::string, int> times;
		{
			std::lock_guard lock(all.guard);
			if (all.seconds.empty() && all.counts.empty()) {
				return;
			}
			rows.assign(all.seconds.begin(), all.seconds.end());
			counted.assign(all.counts.begin(), all.counts.end());
			times = all.times;
			const std::chrono::duration<double> since = std::chrono::steady_clock::now() - all.began;
			whole = since.count();
			all.seconds.clear();
			all.times.clear();
			all.counts.clear();
			all.began = std::chrono::steady_clock::now();
		}
		std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
		std::sort(counted.begin(), counted.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

		std::string table = "load of " + std::string(what) + ": " + std::to_string(static_cast<int>(whole * 1000.f)) + " ms\n";
		for (const auto& [name, seconds] : rows) {
			if (seconds < kWorthShowing) {
				continue;
			}
			char line[256];
			const int share = whole > 0.0 ? static_cast<int>(seconds / whole * 100.0 + 0.5) : 0;
			std::snprintf(line, sizeof(line), "  %-28s %8.0f ms  %3d%%  x%d\n",
				name.c_str(), seconds * 1000.0, share, times[name]);
			table += line;
		}
		for (const auto& [name, many] : counted) {
			char line[256];
			std::snprintf(line, sizeof(line), "  %-28s %8lld\n", name.c_str(), many);
			table += line;
		}
		LogsModule::Logger::LOG_INFO("%s", table.c_str());
		// Beside the executable, so two builds can be put side by side without digging the log out.
		if (FILE* file = std::fopen((FileSystem::executableDir() / "load_times.log").string().c_str(), "a")) {
			std::fputs(table.c_str(), file);
			std::fputc('\n', file);
			std::fclose(file);
		}
	}

	void LoadTrace::reset() {
		auto& all = gathered();
		std::lock_guard lock(all.guard);
		all.seconds.clear();
		all.times.clear();
		all.counts.clear();
		all.began = std::chrono::steady_clock::now();
	}

	void LoadTrace::listen(bool on) {
		auto& all = gathered();
		std::lock_guard lock(all.guard);
		all.on = on;
	}

	bool LoadTrace::listening() {
		auto& all = gathered();
		std::lock_guard lock(all.guard);
		return all.on;
	}
}
