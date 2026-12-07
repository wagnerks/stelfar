#include "hotPatchModule/HotPatch.h"

#include "core/Params.h"
#include "debugModule/DebugPanels.h"
#include "hotPatchModule/Patcher.h"
#include "logsModule/logger.h"

#include <GLFW/glfw3.h>
#include <imgui.h>
#include <json/json.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace SFE::HotPatch {
	namespace {
		using Clock = std::chrono::steady_clock;
		using FileTime = std::filesystem::file_time_type;

		enum class Phase { Idle, Reading, Building, Linking, Waiting };
		const char* phaseName(Phase phase) {
			switch (phase) {
			case Phase::Idle: return "idle";
			case Phase::Reading: return "reading the program";
			case Phase::Building: return "building";
			case Phase::Linking: return "linking";
			case Phase::Waiting: return "waiting for a frame";
			}
			return "?";
		}

		// What one request came to.
		struct Outcome {
			int id = 0;
			bool ok = false;
			std::string summary;
			Report report;
			std::vector<std::string> build; // the build's last lines, its errors first
			double buildSeconds = 0.0;
		};

		struct Service {
			std::mutex mutex;
			std::condition_variable wake;
			std::thread worker;
			bool started = false;
			bool quit = false;
			Settings settings;

			// Asked for, under the mutex.
			bool buildAsked = false;
			bool scanAsked = false;
			int asked = 0;
			std::atomic<bool> watch{ false };

			// Where the work is, and what came of the last.
			Phase phase = Phase::Idle;
			int working = 0; // the request being worked on
			Outcome last;
			bool lastLogged = true;
			int patches = 0;

			// The patch waiting for a frame, and the object files it is of.
			PatchPtr ready;
			Report readyReport;
			std::vector<size_t> readyModules;
			std::vector<FileTime> readyTimes;
			Outcome readyOutcome;
			std::atomic<bool> hasReady{ false };
			int busyFrames = 0;

			// The worker's own.
			Patcher patcher;
			bool opened = false;
			std::string openError;
			std::vector<FileTime> stamps; // each module's object file as the program has it: linked, or patched in
			std::vector<FileTime> refused; // as last refused, not tried again by "watch" till it changes
		};

		Service& service() {
			static Service s;
			return s;
		}

		FileTime writeTime(const std::filesystem::path& path) {
			std::error_code ec;
			const auto time = std::filesystem::last_write_time(path, ec);
			return ec ? FileTime::min() : time;
		}

		std::filesystem::path programPath() {
#ifdef _WIN32
			wchar_t exe[MAX_PATH * 4];
			const DWORD length = GetModuleFileNameW(nullptr, exe, static_cast<DWORD>(std::size(exe)));
			return std::filesystem::path(std::wstring(exe, length));
#else
			return {};
#endif
		}

		// Runs the build command, its output kept: the lines naming an error, then the last ones. The exit code; -1 if it
		// did not start.
		int runBuild(const std::string& command, std::vector<std::string>& lines) {
#ifdef _WIN32
			SECURITY_ATTRIBUTES attributes{ sizeof(attributes), nullptr, TRUE };
			HANDLE readEnd = nullptr, writeEnd = nullptr;
			if (!CreatePipe(&readEnd, &writeEnd, &attributes, 0)) {
				return -1;
			}
			SetHandleInformation(readEnd, HANDLE_FLAG_INHERIT, 0);
			const HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &attributes, OPEN_EXISTING, 0, nullptr);
			STARTUPINFOW startup{ sizeof(startup) };
			startup.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
			startup.wShowWindow = SW_HIDE;
			startup.hStdInput = nothing;
			startup.hStdOutput = writeEnd;
			startup.hStdError = writeEnd;
			const int wideLength = MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, nullptr, 0);
			std::wstring wide(static_cast<size_t>(std::max(wideLength, 1)), L'\0');
			MultiByteToWideChar(CP_UTF8, 0, command.c_str(), -1, wide.data(), wideLength);
			wide.resize(wcslen(wide.c_str()));
			std::wstring line = L"cmd.exe /d /s /c \"" + wide + L"\"";
			PROCESS_INFORMATION process{};
			const BOOL created = CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
			CloseHandle(writeEnd);
			if (nothing != INVALID_HANDLE_VALUE) {
				CloseHandle(nothing);
			}
			if (!created) {
				CloseHandle(readEnd);
				return -1;
			}
			std::deque<std::string> tail;
			std::vector<std::string> errors;
			std::string current;
			char buffer[4096];
			DWORD got = 0;
			while (ReadFile(readEnd, buffer, sizeof(buffer), &got, nullptr) && got > 0) {
				for (DWORD i = 0; i < got; ++i) {
					if (buffer[i] == '\n' || buffer[i] == '\r') {
						if (!current.empty()) {
							if ((current.find(" error ") != std::string::npos || current.find(": error") != std::string::npos
								 || current.find("fatal error") != std::string::npos) && errors.size() < 30) {
								errors.push_back(current);
							}
							tail.push_back(std::move(current));
							if (tail.size() > 12) {
								tail.pop_front();
							}
							current.clear();
						}
						continue;
					}
					current += buffer[i];
				}
			}
			CloseHandle(readEnd);
			WaitForSingleObject(process.hProcess, INFINITE);
			DWORD code = 0;
			GetExitCodeProcess(process.hProcess, &code);
			CloseHandle(process.hProcess);
			CloseHandle(process.hThread);
			lines = errors;
			lines.insert(lines.end(), tail.begin(), tail.end());
			return static_cast<int>(code);
#else
			(void)command;
			(void)lines;
			return -1;
#endif
		}

		void finish(Service& s, Outcome outcome) {
			std::lock_guard lock(s.mutex);
			s.last = std::move(outcome);
			s.lastLogged = false;
			s.phase = Phase::Idle;
		}

		// The object files rebuilt since the program has them; with `settled`, only once every library they went
		// into is written after them -- a build of that library done -- and none is newer than two seconds.
		std::vector<size_t> rebuilt(Service& s, bool settled, std::vector<FileTime>& times) {
			std::vector<size_t> list;
			const auto& modules = s.patcher.modules();
			const auto now = FileTime::clock::now();
			for (size_t i = 0; i < modules.size(); ++i) {
				const FileTime time = writeTime(modules[i].object);
				if (time == FileTime::min() || time <= s.stamps[i]) {
					continue;
				}
				if (settled) {
					if (time == s.refused[i] || now - time < std::chrono::seconds(2)
						|| (!modules[i].library.empty() && writeTime(modules[i].library) < time)) {
						return {};
					}
				}
				list.push_back(i);
				times.push_back(time);
			}
			return list;
		}

		std::string summaryOf(const Report& report) {
			char text[256];
			std::snprintf(text, sizeof(text), "%zu functions new (%d jumps to them), %d left as they were, %d statics kept, "
				"%d added (%d initialised); linked in %.0f ms, put in in %.1f ms", report.changed.size(), report.redirected,
				report.skipped, report.kept, report.added, report.initialised, report.prepareMs, report.applyMs);
			return text;
		}

		void work() {
			Service& s = service();
			for (;;) {
				bool build = false, scan = false;
				int id = 0;
				{
					std::unique_lock lock(s.mutex);
					s.wake.wait_for(lock, std::chrono::seconds(1), [&] { return s.quit || s.buildAsked || s.scanAsked; });
					if (s.quit) {
						return;
					}
					build = s.buildAsked;
					scan = s.scanAsked || build;
					s.buildAsked = s.scanAsked = false;
					id = s.asked;
					if (!scan && !s.watch) {
						continue;
					}
					s.working = id;
				}

				// The program read once, when first wanted.
				if (!s.opened) {
					{
						std::lock_guard lock(s.mutex);
						s.phase = Phase::Reading;
					}
					std::string error;
					if (!s.patcher.open(error)) {
						s.openError = error;
						if (scan) {
							finish(s, { id, false, "the program cannot be patched: " + error });
						}
						else {
							std::lock_guard lock(s.mutex);
							s.phase = Phase::Idle;
						}
						s.watch = false;
						continue;
					}
					// What each object file is in the program: as it was when the program was linked.
					const FileTime linked = writeTime(programPath());
					s.stamps.assign(s.patcher.modules().size(), linked);
					s.refused.assign(s.patcher.modules().size(), FileTime::min());
					s.opened = true;
					std::lock_guard lock(s.mutex);
					s.phase = Phase::Idle;
				}

				Outcome outcome;
				outcome.id = id;
				if (build) {
					if (s.settings.build.empty()) {
						finish(s, { id, false, "no build command: the application names none (EngineConfig::hotPatchBuild)" });
						continue;
					}
					{
						std::lock_guard lock(s.mutex);
						s.phase = Phase::Building;
					}
					const auto started = Clock::now();
					const int code = runBuild(s.settings.build, outcome.build);
					outcome.buildSeconds = std::chrono::duration<double>(Clock::now() - started).count();
					if (code != 0) {
						outcome.summary = code < 0 ? "the build did not start: " + s.settings.build
												   : "the build failed (exit code " + std::to_string(code) + ")";
						finish(s, std::move(outcome));
						continue;
					}
				}

				std::vector<FileTime> times;
				const std::vector<size_t> modules = rebuilt(s, !scan, times);
				if (modules.empty()) {
					if (scan) {
						outcome.ok = true;
						outcome.summary = "nothing rebuilt since the program has it";
						finish(s, std::move(outcome));
					}
					continue;
				}
				{
					std::lock_guard lock(s.mutex);
					s.phase = Phase::Linking;
					s.working = id;
				}
				std::vector<Patcher::Rebuilt> objects;
				for (size_t m : modules) {
					objects.push_back({ s.patcher.modules()[m].object, static_cast<int>(m) });
				}
				Report report;
				PatchPtr patch = s.patcher.prepare(objects, report);
				if (!patch) {
					for (size_t k = 0; k < modules.size(); ++k) {
						s.refused[modules[k]] = times[k];
					}
					outcome.summary = "not patched";
					outcome.report = std::move(report);
					finish(s, std::move(outcome));
					continue;
				}

				// Handed to the main thread, which puts it in at the start of a frame.
				{
					std::unique_lock lock(s.mutex);
					s.ready = std::move(patch);
					s.readyReport = std::move(report);
					s.readyModules = modules;
					s.readyTimes = times;
					s.readyOutcome = std::move(outcome);
					s.busyFrames = 0;
					s.phase = Phase::Waiting;
					s.hasReady = true;
					s.wake.wait(lock, [&] { return s.quit || !s.hasReady; });
					if (s.quit) {
						return;
					}
				}
			}
		}

		void ensureStarted() {
			Service& s = service();
			if (!s.started) {
				s.started = true;
				s.worker = std::thread(work);
			}
		}

		void ask(bool build) {
			Service& s = service();
			ensureStarted();
			std::lock_guard lock(s.mutex);
			(build ? s.buildAsked : s.scanAsked) = true;
			++s.asked;
			s.wake.notify_all();
		}

		Json::Value toJson(const std::vector<std::string>& lines, size_t most) {
			Json::Value list(Json::arrayValue);
			for (size_t i = 0; i < lines.size() && i < most; ++i) {
				list.append(lines[i]);
			}
			return list;
		}

		bool& watchParam() {
			static bool& watch = Params::value("Hot patch", "watch", false,
				{ .help = "Each rebuild of the program's object files patched into it as it lands (a library they go into "
						  "written after them), the running code given their new functions. Off: only when asked -- the "
						  "Hot patch window's buttons, the bridge command hotPatch." });
			return watch;
		}

		void drawPanel() {
			Service& s = service();
			bool& watch = watchParam();
			ImGui::Checkbox("Watch the object files", &watch);
			std::lock_guard lock(s.mutex);
			ImGui::Text("%s; %d patched in", phaseName(s.phase), s.patches);
			ImGui::BeginDisabled(s.phase != Phase::Idle || s.settings.build.empty());
			if (ImGui::Button("Build and patch")) {
				s.buildAsked = true;
				++s.asked;
				s.wake.notify_all();
			}
			ImGui::EndDisabled();
			ImGui::SameLine();
			ImGui::BeginDisabled(s.phase != Phase::Idle);
			if (ImGui::Button("Patch what is rebuilt")) {
				s.scanAsked = true;
				++s.asked;
				s.wake.notify_all();
			}
			ImGui::EndDisabled();
			if (s.last.id == 0 && s.last.summary.empty()) {
				return;
			}
			ImGui::Separator();
			ImGui::PushStyleColor(ImGuiCol_Text, s.last.ok ? ImVec4(0.6f, 0.9f, 0.6f, 1.f) : ImVec4(1.f, 0.55f, 0.5f, 1.f));
			ImGui::TextWrapped("%s", s.last.summary.c_str());
			for (const auto& e : s.last.report.errors) {
				ImGui::TextWrapped("%s", e.c_str());
			}
			for (const auto& line : s.last.build) {
				ImGui::TextWrapped("%s", line.c_str());
			}
			ImGui::PopStyleColor();
			if (!s.last.report.changed.empty() && ImGui::TreeNode("changed", "New code (%zu)", s.last.report.changed.size())) {
				for (const auto& name : s.last.report.changed) {
					ImGui::TextUnformatted(name.c_str());
				}
				ImGui::TreePop();
			}
			if (!s.last.report.warnings.empty() && ImGui::TreeNode("warnings", "Warnings (%zu)", s.last.report.warnings.size())) {
				for (const auto& w : s.last.report.warnings) {
					ImGui::TextWrapped("%s", w.c_str());
				}
				ImGui::TreePop();
			}
		}
	}

	void configure(const Settings& settings) {
		Service& s = service();
		{
			std::lock_guard lock(s.mutex);
			s.settings = settings;
		}
		watchParam();
		DebugPanels::add("Engine", "Hot patch", drawPanel, { 360.f, 200.f });
	}

	void frame(GLFWwindow* window) {
		Service& s = service();
		if (window) {
			static bool held = false;
			const auto down = [window](int a, int b) { return glfwGetKey(window, a) == GLFW_PRESS || glfwGetKey(window, b) == GLFW_PRESS; };
			const bool chord = glfwGetKey(window, GLFW_KEY_F11) == GLFW_PRESS && down(GLFW_KEY_LEFT_CONTROL, GLFW_KEY_RIGHT_CONTROL)
				&& down(GLFW_KEY_LEFT_ALT, GLFW_KEY_RIGHT_ALT);
			if (chord && !held) {
				bool build = false;
				{
					std::lock_guard lock(s.mutex);
					build = !s.settings.build.empty();
				}
				ask(build);
			}
			held = chord;
		}
		const bool watch = watchParam();
		if (watch != s.watch) {
			s.watch = watch;
			if (watch) {
				ensureStarted();
			}
		}

		// What finished since the last frame goes to the log, once.
		{
			std::lock_guard lock(s.mutex);
			if (!s.lastLogged) {
				s.lastLogged = true;
				if (s.last.ok) {
					LogsModule::Logger::LOG_INFO("Hot patch: %s", s.last.summary.c_str());
				}
				else {
					LogsModule::Logger::LOG_ERROR("Hot patch: %s", s.last.summary.c_str());
					for (const auto& e : s.last.report.errors) {
						LogsModule::Logger::LOG_ERROR("  %s", e.c_str());
					}
					for (const auto& line : s.last.build) {
						LogsModule::Logger::LOG_ERROR("  %s", line.c_str());
					}
				}
			}
		}
		if (!s.hasReady) {
			return;
		}

		std::unique_lock lock(s.mutex);
		if (s.busyFrames == 0) {
			// Told before it goes in: a crash it brings has in its report's last lines what came with it.
			const auto& changed = s.readyReport.changed;
			std::string first;
			for (size_t k = 0; k < changed.size() && k < 12; ++k) {
				first += (k ? ", " : "") + changed[k];
			}
			LogsModule::Logger::LOG_INFO("Hot patch: putting in new code of %zu functions%s: %s%s", changed.size(),
				changed.size() >= 100 ? " or more" : "", first.c_str(), changed.size() > 12 ? ", ..." : "");
		}
		const Patcher::Applied applied = s.patcher.apply(*s.ready, s.readyReport);
		if (applied == Patcher::Applied::Busy && ++s.busyFrames < 600) {
			return; // another thread was starting one of its functions: the next frame
		}
		Outcome outcome = std::move(s.readyOutcome);
		outcome.report = std::move(s.readyReport);
		if (applied == Patcher::Applied::Done) {
			for (size_t k = 0; k < s.readyModules.size(); ++k) {
				s.stamps[s.readyModules[k]] = s.readyTimes[k];
			}
			++s.patches;
			outcome.ok = true;
			outcome.summary = "patched in: " + summaryOf(outcome.report);
		}
		else {
			outcome.summary = "not put in: another thread stayed at the start of a function to be patched for 600 frames";
		}
		// An applied patch's memory is the program's now; the handle goes.
		s.ready.reset();
		s.last = std::move(outcome);
		s.lastLogged = false;
		s.phase = Phase::Idle;
		s.hasReady = false;
		s.wake.notify_all();
	}

	void shutdown() {
		Service& s = service();
		{
			std::lock_guard lock(s.mutex);
			s.quit = true;
			s.wake.notify_all();
		}
		if (s.worker.joinable()) {
			s.worker.join();
		}
		s.started = false;
		s.ready.reset();
	}

	const char* commandHelp() {
		return "The running program's code patched from its rebuilt object files (hotPatchModule/HotPatch.h): {\"build\": true} "
			   "runs the build command and patches in what it rebuilt; {\"scan\": true} patches in what something else "
			   "rebuilt; {\"watch\": true|false} patches each rebuild in as it lands (for the session). Each answers at once "
			   "with where things are, as {} does: \"state\", \"asked\" (the request's number), and \"last\", what the last "
			   "request came to (its \"id\", \"ok\", \"summary\", \"errors\", \"build\" lines, \"changed\" functions, numbers; "
			   "{\"find\": \"part of a name\"}: the changed ones with that in their names). "
			   "A layout change of a type (members added, removed, reordered) is not patched: restart.";
	}

	std::string command(const Json::Value& args) {
		Service& s = service();
		if (args.isMember("watch")) {
			watchParam() = args["watch"].asBool();
		}
		if (args.get("build", false).asBool()) {
			ask(true);
		}
		else if (args.get("scan", false).asBool()) {
			ask(false);
		}
		Json::Value out;
		{
			std::lock_guard lock(s.mutex);
			out["state"] = phaseName(s.phase);
			out["asked"] = s.asked;
			out["working"] = s.working;
			out["patches"] = s.patches;
			out["watch"] = watchParam();
			out["build command"] = s.settings.build;
			Json::Value last;
			last["id"] = s.last.id;
			last["ok"] = s.last.ok;
			last["summary"] = s.last.summary;
			last["errors"] = toJson(s.last.report.errors, 40);
			last["warnings"] = toJson(s.last.report.warnings, 40);
			// The functions given new code: the first hundred, or those whose name has {"find"} in it.
			if (args.isObject() && args.isMember("find")) {
				const std::string part = args["find"].asString();
				std::vector<std::string> found;
				for (const auto& name : s.last.report.changed) {
					if (name.find(part) != std::string::npos) {
						found.push_back(name);
					}
				}
				last["changed"] = toJson(found, 200);
			}
			else {
				last["changed"] = toJson(s.last.report.changed, 100);
			}
			last["changedCount"] = static_cast<Json::UInt64>(s.last.report.changed.size());
			last["build"] = toJson(s.last.build, 60);
			last["buildSeconds"] = s.last.buildSeconds;
			last["prepareMs"] = s.last.report.prepareMs;
			last["applyMs"] = s.last.report.applyMs;
			last["redirected"] = s.last.report.redirected;
			last["skipped"] = s.last.report.skipped;
			last["kept"] = s.last.report.kept;
			last["added"] = s.last.report.added;
			last["initialised"] = s.last.report.initialised;
			out["last"] = last;
		}
		Json::StreamWriterBuilder writer;
		writer["indentation"] = "";
		return Json::writeString(writer, out);
	}
}
