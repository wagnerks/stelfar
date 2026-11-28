#include "MaterialPreview.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <format>
#include <string>
#include <vector>

#include <json/value.h>

#include "imgui.h"
#include "assetsModule/AssetsManager.h"
#include "assetsModule/PackedMaps.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/MeshUtils.h"
#include "assetsModule/modelModule/Model.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "propertiesModule/PropertiesSystem.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Debug::MaterialPreview {
	namespace {
		constexpr const char* kSphereAsset = "engine/material_preview_sphere";
		// The ball's rings from pole to pole and its segments round: about 33 000 triangles, each a few centimetres on a
		// ball of a metre, so the relief's tessellation starts from small ones.
		constexpr int kRings = 96;
		constexpr int kSegments = 192;

		// The maps by name, each a material slot.
		struct Map {
			const char* name;
			SFE::MaterialType slot;
		};
		constexpr std::array<Map, 6> kMaps{ {
			{ "albedo", SFE::DIFFUSE },
			{ "normal", SFE::NORMALS },
			{ "height", SFE::HEIGHT },
			{ "roughness", SFE::ROUGHNESS },
			{ "occlusion", SFE::OCCLUSION },
			{ "fur", SFE::FUR },
		} };

		struct State {
			ecss::EntityId entity = ecss::INVALID_ID;
			bool shown = false;
			std::array<std::string, kMaps.size()> maps;
			// Which of its file's channels each map is in (AssetsModule::unpackChannels); none for the file as it is.
			std::array<std::string, kMaps.size()> channels;
			SFE::Relief relief = [] {
				SFE::Relief r;
				r.depth = 0.03f;
				r.steps = 32.f;
				return r;
			}();
			// None until a length is given.
			SFE::Fur fur;
			Math::Vec2 uvScale{ 4.f, 2.f };
			float radius = 0.5f;
			float yaw = 0.f;
			float roughness = 0.6f;
			Math::Vec3 at{};
		};
		State& state() {
			static State s;
			return s;
		}

		// A ball of radius 1 with its texture coordinates round it (u once round the equator, v pole to pole, the picture
		// upright seen from outside) and the tangents a loaded model gets: tiled by the material's uvScale.
		AssetsModule::Model* sphere() {
			auto* assets = AssetsModule::AssetsManager::instance();
			if (auto* existing = assets->getAsset<AssetsModule::Model>(kSphereAsset)) {
				return existing;
			}
			SFE::MeshObject3D part;
			auto& mesh = part.mesh;
			constexpr float pi = 3.14159265358979f;
			for (int ring = 0; ring <= kRings; ++ring) {
				const float v = static_cast<float>(ring) / kRings;
				const float theta = v * pi;
				for (int segment = 0; segment <= kSegments; ++segment) {
					const float u = static_cast<float>(segment) / kSegments;
					// The seam's last column where its first is, to the bit: at 2 pi the sine is not quite 0, and the two
					// columns' triangles left a hairline between them that the trees behind showed through.
					const float phi = (segment == kSegments ? 0.f : u) * 2.f * pi;
					SFE::Vertex3D vertex;
					vertex.normal = { std::sin(phi) * std::sin(theta), std::cos(theta), std::cos(phi) * std::sin(theta) };
					vertex.position = vertex.normal;
					vertex.texCoords = { u, v };
					vertex.texCoords1 = { u, v };
					vertex.color = { 0.f, 0.f, 0.f, 0.f };
					mesh.vertices.push_back(vertex);
				}
			}
			const auto at = [](int ring, int segment) { return static_cast<unsigned>(ring * (kSegments + 1) + segment); };
			for (int ring = 0; ring < kRings; ++ring) {
				for (int segment = 0; segment < kSegments; ++segment) {
					// Anticlockwise seen from outside: down the left side, across the bottom.
					const unsigned tl = at(ring, segment), tr = at(ring, segment + 1), bl = at(ring + 1, segment), br = at(ring + 1, segment + 1);
					if (ring > 0) {
						mesh.indices.insert(mesh.indices.end(), { tl, bl, tr });
					}
					if (ring + 1 < kRings) {
						mesh.indices.insert(mesh.indices.end(), { tr, bl, br });
					}
				}
			}
			SFE::MeshUtils::generateTangents(&mesh, 0);
			part.material.name = "material preview";
			part.material.roughness = 0.6f;
			part.aabb = FrustumModule::AABB(Math::Vec3{ -1.f, -1.f, -1.f }, Math::Vec3{ 1.f, 1.f, 1.f });
			part.transform = Math::Mat4{ 1.f };
			part.nodeName = "ball";
			SFE::Tree<SFE::MeshObject3D> tree;
			tree.addChild(std::move(part));
			return assets->createAsset<AssetsModule::Model>(kSphereAsset, std::move(tree), AssetsModule::Armature{},
				std::vector<AssetsModule::Animation>{});
		}

		// In front of the camera, `distance` metres along its view.
		Math::Vec3 inFront(float distance) {
			if (auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
				const auto& data = render->getRenderData();
				return data.mCameraPos + data.mViewDir * distance;
			}
			return {};
		}

		// The ball made where it is to stand, if it is not yet.
		bool ensureBall() {
			auto& s = state();
			if (s.entity != ecss::INVALID_ID && ECSHandler::registry().contains(s.entity)) {
				return true;
			}
			auto* model = sphere();
			if (!model) {
				return false;
			}
			s.entity = PropertiesModule::PropertiesSystem::spawnModel(model, kSphereAsset, s.at, Math::Vec3{ s.radius }, { 0.f, s.yaw, 0.f });
			return s.entity != ecss::INVALID_ID;
		}

		// The ball's material as the state says: its maps read (a name that does not read is left out), its relief and tiling.
		std::string apply() {
			auto& s = state();
			if (!ensureBall()) {
				return "no ball";
			}
			std::string said;
			if (auto transform = ECSHandler::registry().pinComponent<TransformComponent>(s.entity)) {
				transform->setPos(s.at);
				transform->setScale(Math::Vec3{ s.radius });
				transform->setRotate({ 0.f, s.yaw, 0.f });
			}
			if (auto mesh = ECSHandler::registry().pinComponent<ComponentsModule::MeshComponent>(s.entity)) {
				for (auto& material : mesh->meshMaterials) {
					material.materials.clearMaterials();
					for (size_t i = 0; i < kMaps.size(); ++i) {
						if (s.maps[i].empty()) {
							continue;
						}
						auto* texture = s.channels[i].empty() ? AssetsModule::TextureHandler::loadTexture(s.maps[i])
							: AssetsModule::unpackedTexture(s.maps[i], s.channels[i]);
						if (!texture || !texture->isValid()) {
							said += s.channels[i].empty() ? std::format("{} {} not read; ", kMaps[i].name, s.maps[i])
								: std::format("{} {} not read, or {} not of rgba; ", kMaps[i].name, s.maps[i], s.channels[i]);
							continue;
						}
						material.materials.addMaterial({ kMaps[i].slot, texture->texture, 0 });
					}
					material.relief = s.relief;
					material.fur = s.fur;
					material.uvScale = s.uvScale;
					material.roughness = s.roughness;
					material.hidden = !s.shown;
				}
			}
			SystemsModule::TasksManager::instance()->notify({ s.entity, SystemsModule::TaskType::MATERIAL_UPDATED });
			return said;
		}

		std::string describe() {
			const auto& s = state();
			const auto& r = s.relief;
			const auto& f = s.fur;
			std::string maps;
			for (size_t i = 0; i < kMaps.size(); ++i) {
				if (!s.maps[i].empty()) {
					maps += std::format(" {} {}{}", kMaps[i].name, s.maps[i], s.channels[i].empty() ? "" : " (" + s.channels[i] + ")");
				}
			}
			return std::format("{} at {:.2f} {:.2f} {:.2f}, radius {:.2f} m; depth {:.3f} m mid {:.2f} steps {:.0f} shade {:.2f}{}{}{}{}, "
				"edge {:.0f} px far {:.0f} m, channel {}, tiled {:.2f} x {:.2f}; {};{}", s.shown ? "shown" : "hidden", s.at.x, s.at.y, s.at.z,
				s.radius, r.depth, r.mid, r.steps, r.shade, r.parallax ? ", parallax" : "", r.depthOffset ? ", depth offset" : "",
				r.displace ? ", displaced" : "", r.invert ? ", inverted" : "", r.edgePixels, r.far, static_cast<int>(r.channel), s.uvScale.x, s.uvScale.y,
				f.length > 0.f ? std::format("fur {:.3f} m, {:.0f} shells, {:.0f} strands a unit, thickness {:.2f}, droop {:.2f}, root shade {:.2f}, "
					"to {:.0f} m", f.length, f.shells, f.density, f.thickness, f.droop, f.rootShade, f.far) : std::string("no fur"),
				maps.empty() ? std::string(" no maps") : maps);
		}

		void readNumber(const Json::Value& from, const char* key, float& to) {
			if (from.isMember(key) && from[key].isNumeric()) {
				to = from[key].asFloat();
			}
		}
		void readFlag(const Json::Value& from, const char* key, bool& to) {
			if (from.isMember(key) && from[key].isBool()) {
				to = from[key].asBool();
			}
		}
	}

	const char* commandHelp() {
		return "The material preview ball (Material preview window): {\"show\": true or false, \"distance\": metres in front of "
			"the camera or \"at\": [x, y, z], \"radius\", \"yaw\" (degrees), \"albedo\", \"normal\", \"height\", \"roughness\", "
			"\"occlusion\" (files under the content root, \"\" for none; or {\"file\", \"channels\"}: the map packed in those of "
			"the file's channels, letters of rgba -- one a grey map, two a normal's x and y with its z made again, three rgb, "
			"four rgba), \"roughnessValue\" (with no map), \"uvScale\": [u, v], "
			"\"relief\": {\"depth\" (metres), \"mid\", \"steps\", \"shade\", \"edgePixels\", \"far\", \"channel\" (0 the height "
			"map, 1 the albedo's alpha, 2 the normal's), \"parallax\", \"depthOffset\", \"displace\", \"invert\" (white the lowest)}, "
			"\"fur\": the fur's length map (a file) or its numbers {\"length\" (metres, 0 none), \"shells\", \"density\" (strands a "
			"unit of the coordinates), \"thickness\", \"droop\", \"rootShade\", \"far\"} with its map's \"file\" and \"channels\" "
			"among them, whichever are given; then what it is.";
	}

	std::string command(const Json::Value& args) {
		auto& s = state();
		if (args.isObject()) {
			readFlag(args, "show", s.shown);
			if (args.isMember("at") && args["at"].isArray() && args["at"].size() == 3) {
				s.at = { args["at"][0].asFloat(), args["at"][1].asFloat(), args["at"][2].asFloat() };
			}
			else if (args.isMember("distance") && args["distance"].isNumeric()) {
				s.at = inFront(args["distance"].asFloat());
			}
			else if (s.entity == ecss::INVALID_ID) {
				s.at = inFront(1.6f);
			}
			readNumber(args, "radius", s.radius);
			readNumber(args, "yaw", s.yaw);
			readNumber(args, "roughnessValue", s.roughness);
			for (size_t i = 0; i < kMaps.size(); ++i) {
				if (!args.isMember(kMaps[i].name)) {
					continue;
				}
				const auto& map = args[kMaps[i].name];
				if (map.isString()) {
					s.maps[i] = map.asString();
					s.channels[i].clear();
				}
				else if (map.isObject()) {
					if (map.isMember("file") && map["file"].isString()) {
						s.maps[i] = map["file"].asString();
					}
					if (map.isMember("channels") && map["channels"].isString()) {
						s.channels[i] = map["channels"].asString();
					}
				}
			}
			if (args.isMember("fur") && args["fur"].isObject()) {
				const auto& f = args["fur"];
				readNumber(f, "length", s.fur.length);
				readNumber(f, "shells", s.fur.shells);
				readNumber(f, "density", s.fur.density);
				readNumber(f, "thickness", s.fur.thickness);
				readNumber(f, "droop", s.fur.droop);
				readNumber(f, "rootShade", s.fur.rootShade);
				readNumber(f, "far", s.fur.far);
			}
			if (args.isMember("uvScale") && args["uvScale"].isArray() && args["uvScale"].size() == 2) {
				s.uvScale = { args["uvScale"][0].asFloat(), args["uvScale"][1].asFloat() };
			}
			if (args.isMember("relief") && args["relief"].isObject()) {
				const auto& r = args["relief"];
				readNumber(r, "depth", s.relief.depth);
				readNumber(r, "mid", s.relief.mid);
				readNumber(r, "steps", s.relief.steps);
				readNumber(r, "shade", s.relief.shade);
				readNumber(r, "edgePixels", s.relief.edgePixels);
				readNumber(r, "far", s.relief.far);
				if (r.isMember("channel") && r["channel"].isNumeric()) {
					s.relief.channel = static_cast<uint8_t>(std::clamp(r["channel"].asInt(), 0, 2));
				}
				readFlag(r, "parallax", s.relief.parallax);
				readFlag(r, "depthOffset", s.relief.depthOffset);
				readFlag(r, "displace", s.relief.displace);
				readFlag(r, "invert", s.relief.invert);
			}
		}
		if (!s.shown && s.entity == ecss::INVALID_ID) {
			return describe();
		}
		const auto said = apply();
		return said + describe();
	}

	void panel() {
		auto& s = state();
		Json::Value change(Json::objectValue);
		bool changed = false;
		bool shown = s.shown;
		if (ImGui::Checkbox("Shown", &shown)) {
			change["show"] = shown;
			changed = true;
		}
		ImGui::SameLine();
		if (ImGui::Button("In front of the camera")) {
			change["show"] = true;
			change["distance"] = 1.6f;
			changed = true;
		}
		// The maps by file, under the content root, each with the file's channels it is in (empty: the file as it is):
		// taken when Enter is pressed in either.
		static std::array<std::array<char, 260>, kMaps.size()> typed{};
		static std::array<std::array<char, 8>, kMaps.size()> typedChannels{};
		static bool filled = false;
		if (!filled) {
			filled = true;
			for (size_t i = 0; i < kMaps.size(); ++i) {
				std::snprintf(typed[i].data(), typed[i].size(), "%s", s.maps[i].c_str());
				std::snprintf(typedChannels[i].data(), typedChannels[i].size(), "%s", s.channels[i].c_str());
			}
		}
		const float channelsWidth = ImGui::CalcTextSize("rgba").x + ImGui::GetStyle().FramePadding.x * 4.f;
		for (size_t i = 0; i < kMaps.size(); ++i) {
			ImGui::PushID(static_cast<int>(i));
			ImGui::SetNextItemWidth(ImGui::CalcItemWidth() - channelsWidth - ImGui::GetStyle().ItemInnerSpacing.x);
			bool entered = ImGui::InputText("##file", typed[i].data(), typed[i].size(), ImGuiInputTextFlags_EnterReturnsTrue);
			ImGui::SameLine(0.f, ImGui::GetStyle().ItemInnerSpacing.x);
			ImGui::SetNextItemWidth(channelsWidth);
			entered |= ImGui::InputTextWithHint(i + 1 == kMaps.size() ? "fur length" : kMaps[i].name, "rgba", typedChannels[i].data(),
				typedChannels[i].size(), ImGuiInputTextFlags_EnterReturnsTrue | ImGuiInputTextFlags_CharsNoBlank);
			if (ImGui::IsItemHovered()) {
				ImGui::SetTooltip("The file's channels the map is in: one a grey map, two a normal's x and y, three rgb, four rgba; "
					"empty for the file as it is.");
			}
			ImGui::PopID();
			if (entered) {
				change[kMaps[i].name]["file"] = std::string(typed[i].data());
				change[kMaps[i].name]["channels"] = std::string(typedChannels[i].data());
				changed = true;
			}
		}
		Json::Value relief(Json::objectValue);
		auto r = s.relief;
		const auto number = [&](const char* label, const char* key, float& value, float lo, float hi, const char* format) {
			if (ImGui::SliderFloat(label, &value, lo, hi, format)) {
				relief[key] = value;
			}
		};
		const auto flag = [&](const char* label, const char* key, bool& value) {
			if (ImGui::Checkbox(label, &value)) {
				relief[key] = value;
			}
		};
		number("depth, m", "depth", r.depth, 0.f, 0.25f, "%.3f");
		number("mid", "mid", r.mid, 0.f, 1.f, "%.2f");
		int channel = r.channel;
		if (ImGui::Combo("heights from", &channel, "height map\0albedo alpha\0normal alpha\0")) {
			relief["channel"] = channel;
		}
		flag("parallax", "parallax", r.parallax);
		ImGui::SameLine();
		flag("depth offset", "depthOffset", r.depthOffset);
		ImGui::SameLine();
		flag("displace", "displace", r.displace);
		ImGui::SameLine();
		flag("inverted", "invert", r.invert);
		number("steps", "steps", r.steps, 4.f, 96.f, "%.0f");
		number("own shadow", "shade", r.shade, 0.f, 1.f, "%.2f");
		number("edge, px", "edgePixels", r.edgePixels, 2.f, 32.f, "%.0f");
		number("displaced to, m", "far", r.far, 1.f, 100.f, "%.0f");
		if (!relief.empty()) {
			change["relief"] = relief;
			changed = true;
		}
		Json::Value fur(Json::objectValue);
		auto f = s.fur;
		const auto furNumber = [&](const char* label, const char* key, float& value, float lo, float hi, const char* format) {
			if (ImGui::SliderFloat(label, &value, lo, hi, format)) {
				fur[key] = value;
			}
		};
		furNumber("fur, m", "length", f.length, 0.f, 0.15f, "%.3f");
		furNumber("shells", "shells", f.shells, 1.f, 64.f, "%.0f");
		furNumber("strands a unit", "density", f.density, 20.f, 3000.f, "%.0f");
		furNumber("strand thickness", "thickness", f.thickness, 0.1f, 1.f, "%.2f");
		furNumber("droop", "droop", f.droop, -1.f, 2.f, "%.2f");
		furNumber("root shade", "rootShade", f.rootShade, 0.f, 1.f, "%.2f");
		furNumber("fur drawn to, m", "far", f.far, 1.f, 100.f, "%.0f");
		if (!fur.empty()) {
			// Beside its map's file and channels, if those were entered too.
			for (const auto& key : fur.getMemberNames()) {
				change["fur"][key] = fur[key];
			}
			changed = true;
		}
		float tiles[2] = { s.uvScale.x, s.uvScale.y };
		if (ImGui::SliderFloat2("tiles", tiles, 0.25f, 16.f, "%.2f")) {
			change["uvScale"] = Json::Value(Json::arrayValue);
			change["uvScale"].append(tiles[0]);
			change["uvScale"].append(tiles[1]);
			changed = true;
		}
		float radius = s.radius;
		if (ImGui::SliderFloat("radius, m", &radius, 0.1f, 3.f, "%.2f")) {
			change["radius"] = radius;
			changed = true;
		}
		float yaw = s.yaw;
		if (ImGui::SliderFloat("turned, deg", &yaw, -180.f, 180.f, "%.0f")) {
			change["yaw"] = yaw;
			changed = true;
		}
		float roughness = s.roughness;
		if (ImGui::SliderFloat("roughness (no map)", &roughness, 0.f, 1.f, "%.2f")) {
			change["roughnessValue"] = roughness;
			changed = true;
		}
		if (changed) {
			RuntimeBridge::RuntimeBridge::instance()->queueCommand("materialPreview", change);
		}
	}
}
