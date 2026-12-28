#include "core/Scenes.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <mutex>
#include <optional>
#include <utility>

#include <imgui.h>
#include <json/value.h>
#include <json/writer.h>

#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/LoadProgress.h"
#include "core/LoadTrace.h"
#include "logsModule/logger.h"
#include "propertiesModule/SceneOver.h"

namespace SFE::Scenes {
	namespace {
		// The run's own, not the world's: what changes it.
		World gWorld;          // the main thread's
		std::mutex gMutex;     // over what follows
		std::string gCurrent;
		std::optional<std::string> gAsked;
		std::string gSaid;

		void say(std::string text, const bool error) {
			if (error) {
				LogsModule::Logger::LOG_ERROR("scene: %s", text.c_str());
			}
			else {
				LogsModule::Logger::LOG_INFO("scene: %s", text.c_str());
			}
			std::lock_guard lock(gMutex);
			gSaid = std::move(text);
		}

		void run(const std::string& scene) {
			{
				std::lock_guard lock(gMutex);
				gCurrent = scene;
			}
			gWorld.build(scene);
		}
	}

	void begin(World world, const std::string& scene) {
		if (!world.build) {
			say("no way to put a world together was given", true);
			return;
		}
		gWorld = std::move(world);
		run(scene);
	}

	void ask(std::string scene) {
		std::lock_guard lock(gMutex);
		gAsked = std::move(scene);
	}

	std::string current() {
		std::lock_guard lock(gMutex);
		return gCurrent;
	}

	std::string said() {
		std::lock_guard lock(gMutex);
		return gSaid;
	}

	std::vector<Listed> listed() {
		auto all = gWorld.scenes;
		std::vector<Listed> rest;
		std::error_code error;
		for (const auto& entry : std::filesystem::directory_iterator(FileSystem::resolve("scenes"), error)) {
			if (entry.path().extension() != ".json") {
				continue;
			}
			const auto path = "scenes/" + entry.path().filename().string();
			if (std::none_of(all.begin(), all.end(), [&path](const Listed& one) { return one.path == path; })) {
				rest.push_back({ path, entry.path().stem().string(), {} });
			}
		}
		std::sort(rest.begin(), rest.end(), [](const Listed& a, const Listed& b) { return a.name < b.name; });
		all.insert(all.end(), rest.begin(), rest.end());
		return all;
	}

	void frame() {
		std::optional<std::string> asked;
		{
			std::lock_guard lock(gMutex);
			asked.swap(gAsked);
		}
		if (!asked) {
			return;
		}
		const std::string scene = *asked;
		if (!gWorld.build) {
			say(scene + " not entered: the application has not said how its world is put together", true);
			return;
		}
		// The file, before anything is taken down for it: the world that runs is not left for one that is not there.
		if (!FileSystem::isFileExists(scene) || !PropertiesModule::readSceneFile(scene).isObject()) {
			say(scene + " not entered: no such scene, or it does not read", true);
			return;
		}
		if (const auto why = gWorld.stays ? gWorld.stays() : std::string{}; !why.empty()) {
			say(scene + " not entered: " + why, true);
			return;
		}
		if (gWorld.leave) {
			gWorld.leave();
		}
		const auto began = std::chrono::steady_clock::now();
		LoadTrace::reset();
		LoadProgress::begin(scene);
		Engine::instance()->remakeWorld([&scene] { run(scene); });
		LoadTrace::report(scene);
		if (gWorld.entered) {
			gWorld.entered(scene);
		}
		char took[32];
		std::snprintf(took, sizeof(took), "%.1f s", std::chrono::duration<double>(std::chrono::steady_clock::now() - began).count());
		say(scene + " up in " + took, false);
	}

	std::string command(const std::string& load) {
		if (!load.empty()) {
			ask(load);
			return "asked for " + load + ": taken down and put together at the start of the next frame, {} says how it went";
		}
		Json::Value out;
		out["scene"] = current();
		out["said"] = said();
		auto& scenes = out["scenes"];
		scenes = Json::arrayValue;
		for (const auto& one : listed()) {
			Json::Value entry;
			entry["path"] = one.path;
			entry["name"] = one.name;
			if (!one.group.empty()) {
				entry["group"] = one.group;
			}
			scenes.append(entry);
		}
		Json::StreamWriterBuilder writer;
		writer["indentation"] = "";
		writer["emitUTF8"] = true;
		return Json::writeString(writer, out);
	}

	void drawPanel() {
		const auto here = current();
		ImGui::TextWrapped("Now: %s", here.empty() ? "none" : here.c_str());
		if (const auto last = said(); !last.empty()) {
			ImGui::TextWrapped("Last change: %s", last.c_str());
		}
		// The folder is not gone through each frame: again once the window is opened anew, or by the button.
		static std::vector<Listed> all;
		if (all.empty() || ImGui::IsWindowAppearing() || ImGui::Button("Look for scenes again")) {
			all = listed();
		}
		std::string group;
		for (const auto& one : all) {
			if (one.group != group) {
				group = one.group;
				ImGui::SeparatorText(group.empty() ? "Others" : group.c_str());
			}
			ImGui::PushID(one.path.c_str());
			// The one that runs, begun anew.
			const auto label = one.path == here ? "> " + one.name : one.name;
			if (ImGui::Button(label.c_str(), { -1.f, 0.f })) {
				ask(one.path);
			}
			ImGui::SetItemTooltip("%s", one.path.c_str());
			ImGui::PopID();
		}
	}
}
