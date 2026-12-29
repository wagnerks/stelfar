#include "LoadProgress.h"

#include <algorithm>
#include <chrono>
#include <fstream>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>

#include <GLFW/glfw3.h>

#include <json/reader.h>
#include <json/value.h>
#include <json/writer.h>

#include "Engine.h"
#include "FileSystem.h"
#include "multithreading/Tasks.h"

namespace SFE::LoadProgress {
	namespace {
		struct Going {
			std::mutex guard;
			bool on = false;
			std::chrono::steady_clock::time_point began;
			std::vector<Mark> before;   // the last load's of the name
			double total = 0.0;         // its seconds
			std::vector<Mark> ended;    // this load's so far
			std::unordered_map<std::string, int> endedOf; // how many of each name have ended
			std::vector<std::string> stages; // begun and not ended, the innermost last
			std::function<void(const State&)> told;
		};

		Going& going() {
			static Going one;
			return one;
		}

		// Every load's last marks by its name, beside the executable as load_times.log is: a build's own.
		std::filesystem::path marksFile() {
			return FileSystem::executableDir() / "load_marks.json";
		}

		Json::Value readMarks() {
			Json::Value root(Json::objectValue);
			std::ifstream in(marksFile());
			if (!in.is_open()) {
				return root;
			}
			Json::CharReaderBuilder builder;
			JSONCPP_STRING errors;
			if (!Json::parseFromStream(builder, in, &root, &errors) || !root.isObject()) {
				return Json::Value(Json::objectValue);
			}
			return root;
		}

		double secondsSince(std::chrono::steady_clock::time_point from) {
			return std::chrono::duration<double>(std::chrono::steady_clock::now() - from).count();
		}
	}

	double shareOf(const std::vector<Mark>& before, double total, const std::vector<Mark>& ended, double elapsed) {
		if (total <= 0.0 || before.empty()) {
			return -1.0;
		}
		std::unordered_map<std::string, double> was;
		for (const auto& mark : before) {
			was.emplace(mark.key, mark.at);
		}
		// The furthest the last load had got by a stage that has ended now, and when it ended now.
		double reached = 0.0;
		double reachedAt = 0.0;
		for (const auto& mark : ended) {
			if (const auto it = was.find(mark.key); it != was.end() && it->second > reached) {
				reached = it->second;
				reachedAt = mark.at;
			}
		}
		// The next stage's end past it then, the load's end past the last.
		double next = total;
		for (const auto& mark : before) {
			if (mark.at > reached && mark.at < next) {
				next = mark.at;
			}
		}
		const double at = reached + std::clamp(elapsed - reachedAt, 0.0, (std::max)(next - reached, 0.0));
		return std::clamp(at / total, 0.0, kMost);
	}

	void begin(std::string_view what) {
		const Json::Value root = readMarks();
		const Json::Value& last = root[std::string(what)];
		auto& load = going();
		std::lock_guard lock(load.guard);
		load.on = true;
		load.began = std::chrono::steady_clock::now();
		load.before.clear();
		load.total = last.isObject() ? last.get("total", 0.0).asDouble() : 0.0;
		if (last.isObject() && last["marks"].isArray()) {
			for (const auto& mark : last["marks"]) {
				if (mark.isArray() && mark.size() == 2 && mark[0].isString() && mark[1].isNumeric()) {
					load.before.push_back({ mark[0].asString(), mark[1].asDouble() });
				}
			}
		}
		load.ended.clear();
		load.endedOf.clear();
		load.stages.clear();
	}

	State now() {
		auto& load = going();
		std::lock_guard lock(load.guard);
		State state;
		if (!load.on) {
			return state;
		}
		state.seconds = secondsSince(load.began);
		state.share = shareOf(load.before, load.total, load.ended, state.seconds);
		if (!load.stages.empty()) {
			state.stage = load.stages.back();
		}
		return state;
	}

	bool on() {
		auto& load = going();
		std::lock_guard lock(load.guard);
		return load.on;
	}

	void onProgress(std::function<void(const State&)> told) {
		auto& load = going();
		std::lock_guard lock(load.guard);
		load.told = std::move(told);
	}

	void stageBegan(const std::string& name) {
		auto& load = going();
		std::lock_guard lock(load.guard);
		if (load.on) {
			load.stages.push_back(name);
		}
	}

	void stageEnded(const std::string& name) {
		auto& load = going();
		std::lock_guard lock(load.guard);
		if (!load.on) {
			return;
		}
		if (const auto it = std::find(load.stages.rbegin(), load.stages.rend(), name); it != load.stages.rend()) {
			load.stages.erase(std::next(it).base());
		}
		const int before = load.endedOf[name]++;
		load.ended.push_back({ name + "#" + std::to_string(before), secondsSince(load.began) });
	}

	void tell() {
		std::function<void(const State&)> told;
		{
			auto& load = going();
			std::lock_guard lock(load.guard);
			if (!load.on || !load.told) {
				return;
			}
			told = load.told;
		}
		// Outside the lock: what is told may ask now() again.
		told(now());
	}

	void keepAlive() {
		if (!Singleton<Engine>::isAlive() || !Engine::isMainThread() || !Engine::instance()->getMainWindow()) {
			return;
		}
		static auto last = std::chrono::steady_clock::now();
		const auto now = std::chrono::steady_clock::now();
		if (now - last < std::chrono::milliseconds(kAliveEveryMs)) {
			return;
		}
		last = now;
		glfwPollEvents();
		tell();
	}

	void wait(const Tasks::Handle& task) {
		if (!Singleton<Engine>::isAlive() || !Engine::isMainThread() || !Engine::instance()->getMainWindow()) {
			task.wait();
			return;
		}
		// Looked at every 2 ms: the wait is the rest of the task's seconds, the window's events no oftener than keepAlive's.
		while (!task.ready()) {
			if (Tasks::pump() == 0) {
				std::this_thread::sleep_for(std::chrono::milliseconds(2));
			}
			keepAlive();
		}
	}

	void end(std::string_view what) {
		Json::Value marks(Json::arrayValue);
		double total = 0.0;
		{
			auto& load = going();
			std::lock_guard lock(load.guard);
			if (!load.on) {
				return;
			}
			load.on = false;
			total = secondsSince(load.began);
			for (const auto& mark : load.ended) {
				Json::Value one(Json::arrayValue);
				one.append(mark.key);
				one.append(mark.at);
				marks.append(one);
			}
		}
		Json::Value root = readMarks();
		Json::Value& last = root[std::string(what)];
		last = Json::Value(Json::objectValue);
		last["total"] = total;
		last["marks"] = marks;
		std::ofstream out(marksFile());
		if (out.is_open()) {
			const Json::StreamWriterBuilder builder;
			const std::unique_ptr<Json::StreamWriter> writer(builder.newStreamWriter());
			writer->write(root, &out);
		}
	}
}
