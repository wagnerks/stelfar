#include "propertiesModule/SceneOver.h"

#include <algorithm>
#include <memory>
#include <vector>

#include <json/reader.h>
#include <json/value.h>

#include "core/FileSystem.h"
#include "logsModule/logger.h"

namespace SFE::PropertiesModule {
	namespace {
		constexpr const char* kOver = "Over";
		constexpr const char* kKeep = "Keep";

		void lay(Json::Value& under, const Json::Value& over) {
			if (!under.isObject() || !over.isObject()) {
				under = over;
				return;
			}
			for (const auto& name : over.getMemberNames()) {
				const auto& value = over[name];
				if (value.isNull()) {
					under.removeMember(name);
				}
				else if (under.isMember(name)) {
					lay(under[name], value);
				}
				else {
					under[name] = value;
				}
			}
		}

		void layNode(Json::Value& under, const Json::Value& over) {
			for (const auto& name : over.getMemberNames()) {
				if (name == kOver || name == kKeep) {
					continue;
				}
				if (name != "Children") {
					lay(under[name], over[name]);
					continue;
				}
				auto& children = under["Children"];
				for (const auto& child : over["Children"]) {
					const auto own = std::find_if(children.begin(), children.end(), [&child](const Json::Value& one) { return one["id"] == child["id"]; });
					if (own != children.end() && child.isMember("id")) {
						layNode(*own, child);
					}
					else {
						children.append(child);
					}
				}
			}
		}

		bool parse(const std::string& path, const std::string& text, Json::Value& out) {
			Json::CharReaderBuilder builder;
			builder["collectComments"] = false;
			const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
			std::string errors;
			if (!reader->parse(text.data(), text.data() + text.size(), &out, &errors)) {
				LogsModule::Logger::LOG_ERROR("scene %s does not parse: %s", path.c_str(), errors.c_str());
				return false;
			}
			return true;
		}

		// `path` and what it is over, the lowest last: each one's text, and parsed where `parsed` or where it may name another.
		struct File {
			std::string path;
			std::string text;
			Json::Value read;
		};
		std::vector<File> chainOf(const std::string& path, const bool parsed) {
			std::vector<File> chain;
			for (std::string next = path; !next.empty();) {
				if (std::any_of(chain.begin(), chain.end(), [&next](const File& one) { return one.path == next; })) {
					LogsModule::Logger::LOG_ERROR("scene %s is over itself, by %s", path.c_str(), next.c_str());
					return {};
				}
				auto& file = chain.emplace_back(File{ next, {}, {} });
				if (!FileSystem::isFileExists(next) || !FileSystem::readFile(next, file.text)) {
					LogsModule::Logger::LOG_ERROR("scene %s: no file %s", path.c_str(), next.c_str());
					return {};
				}
				next.clear();
				const bool names = file.text.find(kOver) != std::string::npos;
				if ((parsed || names) && !parse(file.path, file.text, file.read)) {
					return {};
				}
				if (file.read.isObject() && file.read[kOver].isString()) {
					next = file.read[kOver].asString();
				}
			}
			return chain;
		}
	}

	Json::Value sceneOver(Json::Value under, const Json::Value& scene) {
		if (const auto& keep = scene[kKeep]; keep.isArray()) {
			Json::Value kept = Json::arrayValue;
			for (auto& child : under["Children"]) {
				if (std::find(keep.begin(), keep.end(), child["id"]) != keep.end()) {
					kept.append(std::move(child));
				}
			}
			under["Children"] = std::move(kept);
		}
		layNode(under, scene);
		return under;
	}

	Json::Value readSceneFile(const std::string& path) {
		auto chain = chainOf(path, true);
		if (chain.empty()) {
			return {};
		}
		auto scene = std::move(chain.back().read);
		for (size_t i = chain.size(); i-- > 1;) {
			scene = sceneOver(std::move(scene), chain[i - 1].read);
		}
		return scene;
	}

	std::string sceneFileText(const std::string& path) {
		std::string text;
		const auto chain = chainOf(path, false);
		for (const auto& file : chain) {
			// One over none, as it is: what a scene was kept by before there were others.
			text += chain.size() > 1 ? file.text + '\0' : file.text;
		}
		return text;
	}
}
