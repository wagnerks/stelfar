#include "propertiesModule/ModelBinding.h"
#include "propertiesModule/SceneComponents.h"

#include <utility>

#include "assetsModule/modelModule/Model.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/MeshComponent.h"
#include "core/ECSHandler.h"
#include "propertiesModule/PropertiesSystem.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/TasksManager.h"

namespace SFE::PropertiesModule {
	using namespace SFE::ComponentsModule;

	namespace {
		// Written by name rather than by ordinal, so inserting a light type into the enum does
		// not silently turn every saved point light into something else.
		constexpr std::pair<std::string_view, eLightType> kLightTypes[] = {
			{ "none",		 eLightType::NONE },
			{ "directional", eLightType::DIRECTIONAL },
			{ "point",		 eLightType::POINT },
			{ "spot",		 eLightType::SPOT },
		};

		std::string lightTypeName(eLightType type) {
			for (const auto& [name, value] : kLightTypes) {
				if (value == type) {
					return std::string(name);
				}
			}
			return std::string(kLightTypes[0].first);
		}

		eLightType lightTypeFromName(const Json::Value& data) {
			const auto name = data.asString();
			for (const auto& [candidate, value] : kLightTypes) {
				if (candidate == name) {
					return value;
				}
			}
			return eLightType::NONE;
		}
	}

	// ===== TransformComponent =================================================

	void ComponentSerializer<TransformComponent>::save(const TransformComponent& component, Json::Value& data) {
		const auto& scale = component.getScale();
		data["Scale"].append(scale.x);
		data["Scale"].append(scale.y);
		data["Scale"].append(scale.z);

		const auto& pos = component.getPos();
		data["Pos"].append(pos.x);
		data["Pos"].append(pos.y);
		data["Pos"].append(pos.z);

		const auto& rotate = component.getRotate();
		data["Rotate"].append(rotate.x);
		data["Rotate"].append(rotate.y);
		data["Rotate"].append(rotate.z);
	}

	void ComponentSerializer<TransformComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto component = ECSHandler::registry().addComponent<TransformComponent>(entity, entity);
		if (!component) {
			return;
		}

		if (auto val = JsonUtils::getValueArray(data, "Scale")) {
			component->setScale(JsonUtils::getVec3(*val));
		}

		if (auto val = JsonUtils::getValueArray(data, "Pos")) {
			component->setPos(JsonUtils::getVec3(*val));
		}

		if (auto val = JsonUtils::getValueArray(data, "Rotate")) {
			component->setRotate(JsonUtils::getVec3(*val));
		}
	}

	// ===== ModelComponent =====================================================

	void ComponentSerializer<ModelComponent>::save(const ModelComponent& component, Json::Value& data) {
		data["ModelPath"] = component.mPath;
		if (component.collider) {
			data["Collider"] = true;
		}
	}

	void ComponentSerializer<ModelComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto component = ECSHandler::registry().addComponent<ModelComponent>(entity, entity);
		if (!component) {
			return;
		}

		AssetsModule::Model* model = nullptr;
		if (data.isMember("ModelPath")) {
			component->mPath = data["ModelPath"].asString();
			model = AssetsModule::ModelLoader::instance()->load(component->mPath);
		}
		component->collider = data.get("Collider", false).asBool();

		if (model) {
			component->boneMatrices = model->getDefaultBoneMatrices();
			component->armature = model->getArmature();
			component->addMeshData(model->getLODs());
		}
	}

	// ===== LightSourceComponent ===============================================

	void ComponentSerializer<LightSourceComponent>::save(const LightSourceComponent& component, Json::Value& data) {
		data["type"] = lightTypeName(component.getType());
		data["intensity"] = component.getIntensity();

		const auto& color = component.getLightColor();
		data["color"] = Json::arrayValue;
		data["color"].append(color.x);
		data["color"].append(color.y);
		data["color"].append(color.z);

		data["radius"] = component.mRadius;
		data["size"] = component.mSize;
		data["near"] = component.mNear;
		data["linear"] = component.mLinear;
		data["quadratic"] = component.mQuadratic;
		data["with_shadows"] = component.mWithShadows;
		data["shadow_strength"] = component.mShadowStrength;
		data["spot_inner"] = component.mSpotInner;
		data["spot_outer"] = component.mSpotOuter;
		data["flicker"] = component.mFlicker;

		data["bias"] = component.getBias();
		data["samples"] = component.getSamples();

		const auto& texelSize = component.getTexelSize();
		data["texel_size"] = Json::arrayValue;
		data["texel_size"].append(texelSize.x);
		data["texel_size"].append(texelSize.y);
	}

	void ComponentSerializer<LightSourceComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		// The light type is a constructor argument, so it is read before the component exists.
		auto component = ECSHandler::addComponent<LightSourceComponent>(entity, entity, lightTypeFromName(data["type"]));
		if (!component) {
			return;
		}

		if (data.isMember("intensity")) {
			component->setIntensity(data["intensity"].asFloat());
		}
		if (auto val = JsonUtils::getValueArray(data, "color")) {
			component->setLightColor(JsonUtils::getVec3(*val));
		}
		if (data.isMember("radius")) {
			component->mRadius = data["radius"].asFloat();
		}
		if (data.isMember("size")) {
			component->mSize = data["size"].asFloat();
		}
		if (data.isMember("near")) {
			component->mNear = data["near"].asFloat();
		}
		if (data.isMember("linear")) {
			component->mLinear = data["linear"].asFloat();
		}
		if (data.isMember("quadratic")) {
			component->mQuadratic = data["quadratic"].asFloat();
		}
		if (data.isMember("shadow_strength")) {
			component->mShadowStrength = data["shadow_strength"].asFloat();
		}
		if (data.isMember("with_shadows")) {
			component->mWithShadows = data["with_shadows"].asBool();
		}
		if (data.isMember("spot_inner")) {
			component->mSpotInner = data["spot_inner"].asFloat();
		}
		if (data.isMember("spot_outer")) {
			component->mSpotOuter = data["spot_outer"].asFloat();
		}
		if (data.isMember("flicker")) {
			component->mFlicker = data["flicker"].asFloat();
		}
		if (data.isMember("bias")) {
			component->setBias(data["bias"].asFloat());
		}
		if (data.isMember("samples")) {
			component->setSamples(data["samples"].asInt());
		}
		if (auto val = JsonUtils::getValueArray(data, "texel_size")) {
			component->setTexelSize(JsonUtils::getVec2(*val));
		}
	}

	// ===== CascadeShadowComponent =============================================

	void ComponentSerializer<CascadeShadowComponent>::save(const CascadeShadowComponent& component, Json::Value& data) {
		data["cascaded_levels"] = Json::arrayValue;
		for (auto level : component.shadowCascadeLevels) {
			data["cascaded_levels"].append(level);
		}

		data["resolution"] = Json::arrayValue;
		data["resolution"].append(component.resolution.x);
		data["resolution"].append(component.resolution.y);

		data["cascades"] = Json::arrayValue;
		for (auto& cascade : component.cascades) {
			Json::Value cascadeData = Json::objectValue;
			cascadeData["bias"] = cascade.bias;
			cascadeData["samples"] = cascade.samples;

			cascadeData["texel_size"].append(cascade.texelSize.x);
			cascadeData["texel_size"].append(cascade.texelSize.y);

			cascadeData["z_mult"].append(cascade.zMult.x);
			cascadeData["z_mult"].append(cascade.zMult.y);

			data["cascades"].append(cascadeData);
		}

		data["shadow_intensity"] = component.shadowIntensity;
	}

	void ComponentSerializer<CascadeShadowComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto component = ECSHandler::registry().addComponent<CascadeShadowComponent>(entity, entity);
		if (!component) {
			return;
		}

		// The cascade split points are derived from the camera the shadows are rendered for,
		// so the file only carries the per-cascade tuning laid over them.
		auto cameraSystem = ECSHandler::getSystem<SFE::SystemsModule::CameraSystem>();
		auto camera = cameraSystem ? ECSHandler::registry().pinComponent<const CameraComponent>(cameraSystem->getCurrentCamera()) : ecss::PinnedComponent<const CameraComponent>{};
		if (!camera) {
			return;
		}

		component->shadowCascadeLevels.clear();
		for (auto level : data["cascaded_levels"]) {
			component->shadowCascadeLevels.emplace_back(level.asFloat());
		}

		component->resolution = { data["resolution"][0].asFloat(), data["resolution"][1].asFloat() };

		component->updateCascades(camera->getProjection());

		int i = 0;
		for (auto& cascade : component->cascades) {
			auto& cascadeData = data["cascades"][i++];
			cascade.bias = cascadeData["bias"].asFloat();
			cascade.samples = cascadeData["samples"].asInt();

			cascade.texelSize = { cascadeData["texel_size"][0].asFloat(), cascadeData["texel_size"][1].asFloat() };
			cascade.zMult = { cascadeData["z_mult"][0].asFloat(), cascadeData["z_mult"][1].asFloat() };
		}

		component->shadowIntensity = data["shadow_intensity"].asFloat();
	}

	// ===== MaterialComponent ==================================================

	void ComponentSerializer<MaterialComponent>::save(const MaterialComponent& component, Json::Value& data) {
		data["transparent"] = component.transparent;
		data["fragment_shader"] = component.fragmentShader;
		data["casts_shadow"] = component.castsShadow;
		data["opacity"] = component.opacity;
		data["ior"] = component.ior;
		data["transmission"] = component.transmission;
		data["tint"] = Json::arrayValue;
		data["tint"].append(component.tint.x);
		data["tint"].append(component.tint.y);
		data["tint"].append(component.tint.z);
	}

	void ComponentSerializer<MaterialComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto pinned = ECSHandler::registry().pinComponent<MaterialComponent>(entity);
		MaterialComponent* material = pinned.get();
		if (!material) {
			material = ECSHandler::addComponent<MaterialComponent>(entity);
		}
		if (!material) {
			return;
		}

		if (data.isMember("transparent")) {
			material->transparent = data["transparent"].asBool();
		}
		if (data.isMember("fragment_shader")) {
			material->fragmentShader = data["fragment_shader"].asString();
		}
		if (data.isMember("casts_shadow")) {
			material->castsShadow = data["casts_shadow"].asBool();
		}
		if (data.isMember("opacity")) {
			material->opacity = data["opacity"].asFloat();
		}
		if (data.isMember("ior")) {
			material->ior = data["ior"].asFloat();
		}
		if (data.isMember("transmission")) {
			material->transmission = data["transmission"].asFloat();
		}
		if (data.isMember("tint") && data["tint"].isArray() && data["tint"].size() >= 3) {
			material->tint = {
				data["tint"][0].asFloat(),
				data["tint"][1].asFloat(),
				data["tint"][2].asFloat()
			};
		}

		// The mesh carries its own copy of the material values, built from the asset by
		// ModelBinding::bind(); the scene's overrides have to reach it too.
		if (auto mesh = ECSHandler::registry().pinComponent<MeshComponent>(entity)) {
			for (auto& meshMaterial : mesh->meshMaterials) {
				if (data.isMember("transparent") && material->transparent) {
					meshMaterial.transparent = true;
				}
				if (data.isMember("casts_shadow")) {
					meshMaterial.castsShadow = material->castsShadow;
				}
				if (material->transparent) {
					if (data.isMember("fragment_shader")) {
						meshMaterial.fragmentShader = material->fragmentShader;
					}
					if (data.isMember("opacity")) {
						meshMaterial.opacity = material->opacity;
					}
					if (data.isMember("ior")) {
						meshMaterial.ior = material->ior;
					}
					if (data.isMember("transmission")) {
						meshMaterial.transmission = material->transmission;
					}
					if (data.isMember("tint")) {
						meshMaterial.tint = material->tint;
					}
				}
			}
			// The renderer took the mesh's materials when it was bound, before these: it takes them again.
			SFE::SystemsModule::TasksManager::instance()->notify({ entity, SFE::SystemsModule::TaskType::MATERIAL_UPDATED });
		}
	}

	// ===== MediumComponent ===========================================================

	namespace {
		constexpr std::pair<std::string_view, MediumComponent::Shape> kMediumShapes[] = {
			{ "layer", MediumComponent::Shape::Layer },
			{ "shell", MediumComponent::Shape::Shell },
			{ "box", MediumComponent::Shape::Box },
		};
		constexpr std::pair<std::string_view, FieldComponent::Role> kFieldRoles[] = {
			{ "gravity", FieldComponent::Role::Gravity },
			{ "wind", FieldComponent::Role::Wind },
		};
		constexpr std::pair<std::string_view, FieldComponent::Shape> kFieldShapes[] = {
			{ "uniform", FieldComponent::Shape::Uniform },
			{ "radial", FieldComponent::Shape::Radial },
		};

		template <typename T, size_t N>
		std::string nameOf(const std::pair<std::string_view, T> (&names)[N], const T value) {
			for (const auto& [name, v] : names) {
				if (v == value) {
					return std::string(name);
				}
			}
			return std::string(names[0].first);
		}

		template <typename T, size_t N>
		T valueOf(const std::pair<std::string_view, T> (&names)[N], const Json::Value& data, const char* key, const T fallback) {
			if (!data.isMember(key)) {
				return fallback;
			}
			const auto text = data[key].asString();
			for (const auto& [name, v] : names) {
				if (name == text) {
					return v;
				}
			}
			return fallback;
		}

		void putVec3(Json::Value& data, const char* key, const Math::Vec3& v) {
			data[key] = Json::Value(Json::arrayValue);
			data[key].append(v.x);
			data[key].append(v.y);
			data[key].append(v.z);
		}
	}

	void ComponentSerializer<MediumComponent>::save(const MediumComponent& component, Json::Value& data) {
		data["shape"] = nameOf(kMediumShapes, component.shape);
		data["radius"] = component.radius;
		data["inner_radius"] = component.innerRadius;
		data["scale_height"] = component.scaleHeight;
		data["density"] = component.density;
		data["scattering"] = component.scattering;
		data["absorption"] = component.absorption;
		data["anisotropy"] = component.anisotropy;
		putVec3(data, "color", component.color);
		data["noise_scale"] = component.noiseScale;
		data["noise_strength"] = component.noiseStrength;
		putVec3(data, "noise_velocity", component.noiseVelocity);
	}

	void ComponentSerializer<MediumComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto component = ECSHandler::registry().addComponent<MediumComponent>(entity);
		if (!component) {
			return;
		}
		component->shape = valueOf(kMediumShapes, data, "shape", component->shape);
		component->radius = data.get("radius", component->radius).asFloat();
		component->innerRadius = data.get("inner_radius", component->innerRadius).asFloat();
		component->scaleHeight = data.get("scale_height", component->scaleHeight).asFloat();
		component->density = data.get("density", component->density).asFloat();
		component->scattering = data.get("scattering", component->scattering).asFloat();
		component->absorption = data.get("absorption", component->absorption).asFloat();
		component->anisotropy = data.get("anisotropy", component->anisotropy).asFloat();
		if (auto val = JsonUtils::getValueArray(data, "color")) {
			component->color = JsonUtils::getVec3(*val);
		}
		component->noiseScale = data.get("noise_scale", component->noiseScale).asFloat();
		component->noiseStrength = data.get("noise_strength", component->noiseStrength).asFloat();
		if (auto val = JsonUtils::getValueArray(data, "noise_velocity")) {
			component->noiseVelocity = JsonUtils::getVec3(*val);
		}
	}

	// ===== FieldComponent ============================================================

	void ComponentSerializer<FieldComponent>::save(const FieldComponent& component, Json::Value& data) {
		data["role"] = nameOf(kFieldRoles, component.role);
		data["shape"] = nameOf(kFieldShapes, component.shape);
		putVec3(data, "direction", component.direction);
		data["strength"] = component.strength;
		data["reference"] = component.reference;
		data["falloff"] = component.falloff;
	}

	void ComponentSerializer<FieldComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		if (auto field = ECSHandler::registry().addComponent<FieldComponent>(entity)) {
			field->role = valueOf(kFieldRoles, data, "role", field->role);
			field->shape = valueOf(kFieldShapes, data, "shape", field->shape);
			if (auto val = JsonUtils::getValueArray(data, "direction")) {
				field->direction = JsonUtils::getVec3(*val);
			}
			field->strength = data.get("strength", field->strength).asFloat();
			field->reference = data.get("reference", field->reference).asFloat();
			field->falloff = data.get("falloff", field->falloff).asFloat();
		}
	}

	// ===== AudioSourceComponent ===============================================

	void ComponentSerializer<AudioSourceComponent>::save(const AudioSourceComponent& component, Json::Value& data) {
		data["path"] = component.mPath;
		data["volume"] = component.mVolume;
		data["pitch"] = component.mPitch;
		data["min_distance"] = component.mMinDistance;
		data["max_distance"] = component.mMaxDistance;
		data["loop"] = component.mLoop;
		data["spatial"] = component.mSpatial;
		data["stream"] = component.mStream;
		data["playing"] = component.mPlaying;
	}

	void ComponentSerializer<AudioSourceComponent>::load(ecss::EntityId entity, const Json::Value& data) {
		auto component = ECSHandler::registry().addComponent<AudioSourceComponent>(entity);
		if (!component) {
			return;
		}
		component->mPath = data.get("path", component->mPath).asString();
		component->mVolume = data.get("volume", component->mVolume).asFloat();
		component->mPitch = data.get("pitch", component->mPitch).asFloat();
		component->mMinDistance = data.get("min_distance", component->mMinDistance).asFloat();
		component->mMaxDistance = data.get("max_distance", component->mMaxDistance).asFloat();
		component->mLoop = data.get("loop", component->mLoop).asBool();
		component->mSpatial = data.get("spatial", component->mSpatial).asBool();
		component->mStream = data.get("stream", component->mStream).asBool();
		component->mPlaying = data.get("playing", component->mPlaying).asBool();
	}

	// ===== The table ==========================================================

	namespace {
		// The engine's own, and the games' after them: a game's component may be read only once the
		// engine's are in, and the order here is the order both directions walk.
		std::vector<ComponentRegistry::Entry>& table() {
			static std::vector<ComponentRegistry::Entry> table = ComponentRegistry::engineEntries();
			return table;
		}
	}

	void ComponentRegistry::add(Entry entry) {
		table().push_back(entry);
	}

	const std::vector<ComponentRegistry::Entry>& ComponentRegistry::entries() {
		return table();
	}

	std::vector<ComponentRegistry::Entry> ComponentRegistry::engineEntries() {
		return {
			entryFor<ModelComponent>(LoadPhase::Direct),
			entryFor<TransformComponent>(LoadPhase::Direct),
			entryFor<LightSourceComponent>(LoadPhase::Direct),
			// Saved for inspection only: restoring it needs the camera projection the cascades
			// are split against, which a scene load does not have yet. CascadedShadowPass
			// restores it from its own file, through deserializeProperty().
			entryFor<CascadeShadowComponent>(LoadPhase::Never),
			// After ModelBinding::bind(): the values are written through into the mesh materials
			// it just built.
			entryFor<MaterialComponent>(LoadPhase::AfterBind),
			entryFor<MediumComponent>(LoadPhase::Direct),
			entryFor<FieldComponent>(LoadPhase::Direct),
			entryFor<AudioSourceComponent>(LoadPhase::Direct),
		};
	}
}
