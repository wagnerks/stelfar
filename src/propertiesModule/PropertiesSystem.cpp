#include "propertiesModule/PropertiesSystem.h"
#include "propertiesModule/ModelBinding.h"
#include "propertiesModule/SceneEvents.h"
#include "propertiesModule/SceneFilter.h"
#include "propertiesModule/SceneOver.h"
#include "core/FileSystem.h"
#include "renderModule/DeviceThread.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>
#include <unordered_set>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/CascadeShadowComponent.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/IsDrawableComponent.h"
#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/ModelComponent.h"
#include "systemsModule/systems/PhysicsSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/Hierarchy.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Pending.h"
#include "core/LoadTrace.h"
#include "core/LoadProgress.h"
#include "core/BinaryCache.h"
#include "logsModule/logger.h"
#include <filesystem>
#include <json/reader.h>
#include <json/writer.h>
#include "core/Engine.h"
#include "core/WorldState.h"
#include "rhi/GraphicsBackend.h"
#include <functional>
#include "componentsModule/CameraComponent.h"
#include "mathModule/VectorOperations.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/TasksManager.h"
#include "multithreading/Tasks.h"
#include <memory>

namespace SFE::PropertiesModule {
	namespace {
		// An entity that stands somewhere, with nothing to draw yet.
		ecss::EntityId standEntity(const Math::Vec3& pos, const Math::Vec3& scale, const Math::Vec3& rotate) {
			const auto entity = ECSHandler::registry().takeEntity();
			auto transformComp = ECSHandler::addComponent<TransformComponent>(entity, entity);
			transformComp->setPos(pos);
			transformComp->setScale(scale);
			transformComp->setRotate(rotate);
			// A model spawned before RenderSystem exists never reaches it through the transform notify, so the render
			// copy is filled here rather than left to the notify. It is computed from the spawn values, the way
			// reloadTransform does for an entity with no parent, instead of reloading the component: the setters above
			// have already woken TransformSystem, whose worker may be reloading the same component right now.
			const auto rotation = Math::Quaternion<float>::fromEulerDegrees(rotate);
			const auto seed = Math::translate(Math::Mat4{ 1.f }, pos) * rotation.toMat4() * Math::scale(Math::Mat4{ 1.f }, scale);
			ECSHandler::registry().addComponent<ComponentsModule::TransformMatComp>(entity, seed);
			return entity;
		}

		// The model it is of, by its path alone: what is drawn of it comes with dressEntity.
		void nameModel(const ecss::EntityId entity, const std::string& path) {
			ECSHandler::addComponent<ModelComponent>(entity, entity)->mPath = path;
		}

		// An entity that stands and names a model that is in, given what it is drawn with. Its bounds last: a worker works them
		// out (AABBSystem) from the model it finds on the entity.
		void dressEntity(const ecss::EntityId entity, AssetsModule::Model& model) {
			if (auto component = ECSHandler::registry().pinComponent<ModelComponent>(entity)) {
				component->boneMatrices = model.getDefaultBoneMatrices();
				component->armature = model.getArmature();
				component->setModel(model.getLODs());
			}
			ECSHandler::addComponent<SFE::ComponentsModule::AABBComponent>(entity)->aabbScale = 1.f;
			ECSHandler::addComponent<IsDrawableComponent>(entity);
			ModelBinding::bind(entity);
			if (auto transform = ECSHandler::registry().pinComponent<TransformComponent>(entity)) {
				SystemsModule::TasksManager::instance()->notify({ entity, SystemsModule::TRAHSFORM_RELOADED, transform.get() });
			}
		}

		ecss::EntityId spawnModelEntity(AssetsModule::Model* model, const std::string& path, const Math::Vec3& pos, const Math::Vec3& scale,
			const Math::Vec3& rotate = {}) {
			if (!SFE::Engine::instance()->isAlive() || !model) {
				return ecss::INVALID_ID;
			}
			const auto entity = standEntity(pos, scale, rotate);
			nameModel(entity, path);
			dressEntity(entity, *model);
			return entity;
		}

		// The models read by workers for entities that stand already (spawnSoon): each once, with those that wait for it. The
		// main thread's.
		std::unordered_map<std::string, std::vector<ecss::EntityId>>& modelsComing() {
			static std::unordered_map<std::string, std::vector<ecss::EntityId>> coming;
			static const Pending::Source left{ "models read", [] { return coming.size(); } };
			return coming;
		}

		// The model `path` names is in, or does not read: those that waited for it and still stand are drawn.
		void modelCame(const std::string& path) {
			const auto waited = modelsComing().extract(path);
			auto* model = AssetsModule::AssetsManager::instance()->getAsset<AssetsModule::Model>(path);
			if (waited.empty() || !model) {
				return;
			}
			for (const auto entity : waited.mapped()) {
				bool drawn = false;
				if (const auto component = ECSHandler::registry().pinComponent<const ModelComponent>(entity); component && component->mPath == path) {
					drawn = !component->getModel().meshes.empty();
				}
				else {
					continue; // gone meanwhile, its number another's now
				}
				if (drawn) {
					ModelBinding::setModel(entity, *model); // with the copies of its textures
				}
				else {
					dressEntity(entity, *model);
				}
			}
		}

		// What an entity's transform makes of it, from its values as they are now: not from the rotation the transform
		// system works out from them on its worker, a frame later.
		Math::Mat4 localOf(const TransformComponent& transform) {
			return Math::translate(Math::Mat4{ 1.f }, transform.getPos())
				* Math::Quaternion<float>::fromEulerDegrees(transform.getRotate()).toMat4()
				* Math::scale(Math::Mat4{ 1.f }, transform.getScale());
		}

		// Where an entity stands in the world, as its own transform and its parents' are now.
		Math::Mat4 worldOf(ecss::EntityId entity) {
			Math::Mat4 world{ 1.f };
			for (auto at = entity; at != ecss::INVALID_ID; at = Hierarchy::parent(at)) {
				if (const auto transform = ECSHandler::registry().pinComponent<const TransformComponent>(at)) {
					world = localOf(*transform.get()) * world;
				}
			}
			return world;
		}

		std::function<void(Json::Value&)>& sceneFilter() {
			static std::function<void(Json::Value&)> filter;
			return filter;
		}

		void filterScene(Json::Value& scene) {
			if (sceneFilter() && scene.isObject()) {
				sceneFilter()(scene);
			}
		}

		std::function<void(const Json::Value&)>& sceneAheadWork() {
			static std::function<void(const Json::Value&)> work;
			return work;
		}

		std::function<std::string()>& sceneInputs() {
			static std::function<std::string()> inputs;
			return inputs;
		}

		bool parseJson(const std::string& text, Json::Value& out) {
			Json::CharReaderBuilder builder;
			builder["collectComments"] = false;
			const std::unique_ptr<Json::CharReader> reader(builder.newCharReader());
			std::string errors;
			if (!reader->parse(text.data(), text.data() + text.size(), &out, &errors)) {
				LogsModule::Logger::LOG_ERROR("scene does not parse: %s", errors.c_str());
				return false;
			}
			return true;
		}

		// The scene file at `path`, laid over what it is over (SceneOver.h), as the filter makes it: from the cache where the
		// filter has inputs and neither they nor the files changed since it was kept (setSceneFilter).
		Json::Value filteredScene(const std::string& path) {
			if (!sceneFilter() || !sceneInputs()) {
				auto read = readSceneFile(path);
				filterScene(read);
				return read;
			}
			const std::string text = sceneFileText(path);
			if (text.empty()) {
				return {};
			}
			const auto key = BinaryCache::hash(text + '\0' + sceneInputs()());
			const auto name = "scene_" + std::filesystem::path(path).stem().string();
			const auto file = BinaryCache::path(name, key);
			// A scene is kept as made by the last few inputs it was loaded with: another program of the same content (another
			// checkout's, a run with a number of its own) comes and goes without this one's made anew.
			constexpr size_t kKeptScenes = 16;
			{
				LoadTrace::Step step("scene from the cache");
				std::string kept;
				BinaryCache::Reader reader(file);
				reader.text(kept);
				if (Json::Value scene; reader && parseJson(kept, scene) && scene.isObject()) {
					BinaryCache::used(file);
					return scene;
				}
			}
			auto scene = readSceneFile(path);
			if (!scene.isObject()) {
				return {};
			}
			filterScene(scene);
			LoadTrace::Step step("scene into the cache");
			Json::StreamWriterBuilder builder;
			builder["indentation"] = "";
			BinaryCache::Writer writer(file);
			writer.text(Json::writeString(builder, scene));
			if (writer.commit()) {
				BinaryCache::keepNewest(name, kKeptScenes);
			}
			return scene;
		}

		// The scene loadScene read last: from where, made into what, and as it now runs -- the file as it was read, with
		// what reloadScene has taken up of it since.
		struct LoadedScene {
			std::string path;
			ecss::EntityId root = ecss::INVALID_ID;
			Json::Value read;
		};
		LoadedScene& loadedScene() {
			static LoadedScene scene;
			static const WorldState ofTheWorld(scene.path, scene.root, scene.read);
			return scene;
		}

		// The components that take the scene being read again. The media and the fields are read where they are used,
		// every frame, so being read again is all they need.
		std::unordered_map<std::string, PropertiesSystem::Reloadable>& reloadables() {
			static std::unordered_map<std::string, PropertiesSystem::Reloadable> table{
				{ "MediumComponent", { [](ecss::EntityId, const Json::Value&) { return true; }, {} } },
				{ "FieldComponent", { [](ecss::EntityId, const Json::Value&) { return true; }, {} } },
			};
			return table;
		}

		constexpr const char* kTransform = "TransformComponent";
		constexpr const char* kModel = "ModelComponent";

		// Whether a "Properties" object holds nothing but where an entity stands and what it looks like.
		bool placedOnly(const Json::Value& properties) {
			for (const auto& name : properties.getMemberNames()) {
				if (name != kTransform && name != kModel) {
					return false;
				}
			}
			return true;
		}

		// An entity of nothing but where it stands and what it looks like, and its children the same: no system has
		// built anything of its own from it, so it may be made and taken out while the game runs.
		bool plain(const Json::Value& node) {
			if (!placedOnly(node["Properties"])) {
				return false;
			}
			for (const auto& child : node["Children"]) {
				if (!plain(child)) {
					return false;
				}
			}
			return true;
		}

		// What reloadScene did, and what it left for a restart ("id component what").
		struct Reload {
			int moved = 0;
			int swapped = 0;
			int made = 0;
			int removed = 0;
			int read = 0;
			std::vector<std::string> waiting;
			std::vector<ecss::EntityId> gone;      // to be taken out, children with them
			std::vector<ecss::EntityId> colliders; // whose static colliders are built again
		};

		// An entity as the file has it made under `parent`, as loadScene makes one: the render copy of its transform
		// seeded, its children's too.
		void make(ecss::EntityId parent, const Json::Value& node, Reload& reload) {
			auto& registry = ECSHandler::registry();
			const auto entity = registry.takeEntity();
			PropertiesSystem::fillTree(entity, node);
			Hierarchy::setParent(entity, parent);
			auto nodes = Hierarchy::descendants(entity);
			nodes.insert(nodes.begin(), entity);
			for (const auto id : nodes) {
				if (registry.hasComponent<TransformComponent>(id) && !registry.hasComponent<ComponentsModule::TransformMatComp>(id)) {
					registry.addComponent<ComponentsModule::TransformMatComp>(id, worldOf(id));
				}
				reload.colliders.push_back(id);
			}
			++reload.made;
		}

		// One entity of the scene: `was`, the file as last taken up, against `now`, the file read again. What changed is
		// taken up where it can be, and the entity answered as it now runs: as `now` has it, but as `was` had what waits.
		Json::Value reloadNode(ecss::EntityId entity, const Json::Value& was, const Json::Value& now, Reload& reload) {
			auto& registry = ECSHandler::registry();
			const auto id = now.get("id", "").asString();
			const auto& before = was["Properties"];
			const auto& after = now["Properties"];
			Json::Value kept = now;
			kept.removeMember("Children");
			const auto wait = [&](const char* name, const std::string& what) {
				reload.waiting.push_back(id + " " + name + " " + what);
				if (before.isMember(name)) {
					kept["Properties"][name] = before[name];
				}
				else {
					kept["Properties"].removeMember(name);
				}
			};

			// Moved, turned or scaled: set there, when everything else on it can follow -- as its serializer reads it,
			// what the file leaves out at its default.
			if (before[kTransform] != after[kTransform]) {
				std::vector<const PropertiesSystem::Reloadable*> following;
				std::string keeps;
				for (const auto& name : after.getMemberNames()) {
					if (name == kTransform || name == kModel) {
						continue;
					}
					const auto found = reloadables().find(name);
					if (found == reloadables().end() || !found->second.moved) {
						keeps += (keeps.empty() ? "" : ", ") + name;
						continue;
					}
					following.push_back(&found->second);
				}
				bool set = false;
				if (auto transform = registry.pinComponent<TransformComponent>(entity); transform && after.isMember(kTransform) && keeps.empty()) {
					const auto& data = after[kTransform];
					const auto value = [&](const char* key, const Math::Vec3& otherwise) {
						const auto* array = JsonUtils::getValueArray(data, key);
						return array ? JsonUtils::getVec3(*array) : otherwise;
					};
					transform->setScale(value("Scale", Math::Vec3{ 1.f }));
					transform->setPos(value("Pos", Math::Vec3{ 0.f }));
					transform->setRotate(value("Rotate", Math::Vec3{ 0.f }));
					set = true;
				}
				if (!set) {
					wait(kTransform, keeps.empty() ? "changed" : "changed, and what is on it cannot follow: " + keeps);
				}
				else {
					const auto world = worldOf(entity);
					for (const auto* follower : following) {
						follower->moved(entity, world);
					}
					reload.colliders.push_back(entity);
					for (const auto child : Hierarchy::descendants(entity)) {
						reload.colliders.push_back(child);
					}
					++reload.moved;
				}
			}

			// Another model, or its collider on or off: only on an entity of nothing else, which no system took anything
			// from.
			if (before[kModel] != after[kModel]) {
				const auto& data = after[kModel];
				const auto path = data.get("ModelPath", "").asString();
				auto* model = path.empty() ? nullptr : AssetsModule::ModelLoader::instance()->load(path);
				if (!after.isMember(kModel) || !placedOnly(after) || !model) {
					wait(kModel, !after.isMember(kModel) ? "taken off" : !model ? "does not read" : "changed");
				}
				else {
					if (auto component = registry.pinComponent<ModelComponent>(entity)) {
						component->mPath = path;
						component->collider = data.get("Collider", false).asBool();
					}
					else {
						ComponentSerializer<ModelComponent>::load(entity, data);
					}
					ModelBinding::setModel(entity, *model);
					reload.colliders.push_back(entity);
					++reload.swapped;
				}
			}

			// The rest in the order a load reads them, each as it says it takes being read again.
			for (const auto phase : { LoadPhase::Direct, LoadPhase::AfterBind }) {
				for (const auto& entry : ComponentRegistry::entries()) {
					const char* name = entry.name.data();
					if (entry.loadPhase != phase || entry.name == kTransform || entry.name == kModel || before[name] == after[name]) {
						continue;
					}
					const auto found = reloadables().find(name);
					if (!before.isMember(name) || !after.isMember(name)) {
						wait(name, after.isMember(name) ? "put on" : "taken off");
					}
					else if (found == reloadables().end() || !found->second.read) {
						wait(name, "changed");
					}
					else {
						entry.load(entity, after[name]);
						if (found->second.read(entity, before[name])) {
							++reload.read;
						}
						else {
							entry.load(entity, before[name]);
							wait(name, "changed");
						}
					}
				}
			}

			// Its children, known by their ids: one in both taken up in turn; one new to the file made and one gone from
			// it taken out, when it is plain -- else that waits too. One without an id is left as it was made.
			std::unordered_map<std::string, ecss::EntityId> running;
			for (const auto child : Hierarchy::children(entity)) {
				if (const auto debug = registry.pinComponent<const DebugDataComponent>(child)) {
					running.emplace(debug->stringId, child);
				}
			}
			std::unordered_map<std::string, const Json::Value*> earlier;
			for (const auto& child : was["Children"]) {
				earlier.emplace(child.get("id", "").asString(), &child);
			}
			Json::Value children = Json::arrayValue;
			std::unordered_set<std::string> named;
			for (const auto& child : now["Children"]) {
				const auto childId = child.get("id", "").asString();
				named.insert(childId);
				const auto old = earlier.find(childId);
				const auto live = running.find(childId);
				if (childId.empty()) {
					children.append(child);
				}
				else if (old == earlier.end()) {
					if (plain(child)) {
						make(entity, child, reload);
						children.append(child);
					}
					else {
						reload.waiting.push_back(childId + " new");
					}
				}
				else if (live != running.end()) {
					children.append(reloadNode(live->second, *old->second, child, reload));
				}
				else {
					children.append(*old->second);
				}
			}
			for (const auto& child : was["Children"]) {
				const auto childId = child.get("id", "").asString();
				const auto live = running.find(childId);
				if (childId.empty() || named.contains(childId) || live == running.end()) {
					continue;
				}
				if (plain(child)) {
					reload.gone.push_back(live->second);
					++reload.removed;
				}
				else {
					reload.waiting.push_back(childId + " taken out");
					children.append(child);
				}
			}
			if (!children.empty()) {
				kept["Children"] = std::move(children);
			}
			return kept;
		}
	}

	void setSceneFilter(std::function<void(Json::Value&)> filter, std::function<std::string()> inputs) {
		sceneFilter() = std::move(filter);
		sceneInputs() = std::move(inputs);
	}

	namespace {
		// A scene being read ahead (readSceneAhead), for loadScene to take.
		struct SceneAhead {
			std::string path;
			Json::Value read;
			Tasks::Handle done;
		};
		std::unique_ptr<SceneAhead>& sceneAhead() {
			static std::unique_ptr<SceneAhead> ahead;
			static const auto ofTheWorld = WorldState::by([] { ahead.reset(); });
			return ahead;
		}

		// The scene file at `path` read, as the filter makes it.
		Json::Value readScene(const std::string& path) {
			LoadTrace::Step step("scene file");
			return filteredScene(path);
		}
	}

	void readSceneAhead(const std::string& path) {
		auto ahead = std::make_unique<SceneAhead>();
		ahead->path = path;
		auto* reading = ahead.get();
		ahead->done = Tasks::run([reading] {
			reading->read = readScene(reading->path);
			if (sceneAheadWork() && reading->read.isObject()) {
				LoadTrace::Step step("scene made ahead");
				sceneAheadWork()(reading->read);
			}
		}, Tasks::Priority::Normal, "Scene read ahead");
		sceneAhead() = std::move(ahead);
	}

	void setSceneAhead(std::function<void(const Json::Value&)> work) {
		sceneAheadWork() = std::move(work);
	}

	namespace {
		// A scene loaded or reloaded changes the world, its assets and what the device holds at once, through many
		// listeners: the frame the device's thread may still be recording (RenderSystem::update gives it over without
		// waiting) is finished first, so none of that changes under it.
		void finishDeviceFrame() {
			Render::DeviceThread::run([] {}, "Scene change");
		}
	}

	ecss::EntityId PropertiesSystem::loadScene(std::string_view path) {
		if (!FileSystem::isFileExists(path)) {
			return ecss::INVALID_ID;
		}
		finishDeviceFrame();

		auto scene = ECSHandler::registry().takeEntity();
		Json::Value read;
		if (auto& ahead = sceneAhead(); ahead && ahead->path == path) {
			LoadTrace::Step step("scene file waited for");
			// Seconds, in one wait: the window kept answering and the load's bar going meanwhile.
			LoadProgress::wait(ahead->done);
			read = std::move(ahead->read);
			ahead.reset();
		}
		else {
			read = readScene(std::string(path));
		}
		{
			LoadTrace::Step step("entities and components");
			fillTree(scene, read);
		}
		loadedScene() = { std::string(path), scene, read };

		// The scene's entities in the order the file lists them, depth first: the order fillTree made them in, which is
		// their ids' order.
		std::vector<ecss::EntityId> nodes;
		for (std::vector<ecss::EntityId> open{ scene }; !open.empty();) {
			const auto id = open.back();
			open.pop_back();
			nodes.push_back(id);
			// The file's order (Hierarchy::children).
			const auto children = Hierarchy::children(id);
			open.insert(open.end(), children.rbegin(), children.rend());
		}

		// Every entity of the scene where the file puts it before anything is told of it, parents before children, both
		// copies of its transform -- whether RenderSystem exists yet or not. The render copy, which a scene loaded before
		// RenderSystem never gets through the transform notify (as spawnModelEntity), and which RenderSystem, listening
		// during a load, may have written from a transform a worker reloaded before fillTree hung the entity under its
		// parent (it loads a child's components first). And the component's own matrix, worked out again here (marked
		// dirty, reloaded) so that no worker still holding the entity's dirty flag works it out after, then set to the same
		// product whichever thread reloaded it.
		std::unordered_map<ecss::EntityId, Math::Mat4> world;
		{
		LoadTrace::Step seeding("world transforms");
		for (const auto id : nodes) {
			const auto transform = ECSHandler::registry().pinComponent<TransformComponent>(id);
			if (!transform) {
				continue;
			}
			const auto local = localOf(*transform.get());
			const auto parent = world.find(Hierarchy::parent(id));
			const auto matrix = parent != world.end() ? parent->second * local : local;
			world[id] = matrix;
			transform->markDirty();
			transform->reloadTransform();
			transform->setTransform(matrix);
			ECSHandler::registry().addComponent<ComponentsModule::TransformMatComp>(id, matrix);
		}
		}
		LoadTrace::count("entities", static_cast<long long>(nodes.size()));

		// Whatever takes something of a scene (the physics: its static colliders) takes it of this one now, every entity of
		// it standing where the file puts it; in the order they subscribed (SceneEvents.h).
		{
			LoadTrace::Step listeners("scene listeners");
			emitSceneLoaded({ std::string(path), scene, std::move(nodes) });
		}
		return scene;
	}

	std::string PropertiesSystem::reloadScene() {
		auto& scene = loadedScene();
		if (scene.root == ecss::INVALID_ID || !ECSHandler::registry().contains(scene.root)) {
			return "no scene loaded";
		}
		if (!FileSystem::isFileExists(scene.path)) {
			return "no file at " + scene.path;
		}
		auto fresh = filteredScene(scene.path);
		if (!fresh.isObject()) {
			return scene.path + " does not read";
		}
		finishDeviceFrame();

		Reload reload;
		auto kept = reloadNode(scene.root, scene.read, fresh, reload);

		// What went from the file taken out with its children, destroyed.
		if (!reload.gone.empty()) {
			std::vector<ecss::EntityId> doomed;
			for (const auto entity : reload.gone) {
				const auto below = Hierarchy::descendants(entity);
				Hierarchy::detach(entity);
				doomed.push_back(entity);
				doomed.insert(doomed.end(), below.begin(), below.end());
			}
			reload.colliders.insert(reload.colliders.end(), doomed.begin(), doomed.end());
			SystemsModule::RenderSystem::WorldMutateGuard worldLock;
			if (!Engine::isMainThread()) {
				if (auto* render = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
					worldLock = render->lockWorldMutate();
				}
			}
			ECSHandler::destroyEntities(doomed);
		}

		// The static colliders of what moved, took another model, was made or went.
		std::ranges::sort(reload.colliders);
		reload.colliders.erase(std::unique(reload.colliders.begin(), reload.colliders.end()), reload.colliders.end());
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		for (const auto entity : reload.colliders) {
			if (physics) {
				physics->replaceStatic(entity, SystemsModule::PhysicsSystem::staticShapes(entity, worldOf(entity)));
			}
		}
		scene.read = std::move(kept);

		std::string said;
		const auto count = [&](int n, const char* what) {
			if (n > 0) {
				said += (said.empty() ? "" : ", ") + std::to_string(n) + " " + what;
			}
		};
		count(reload.moved, "moved");
		count(reload.swapped, "given another model");
		count(reload.made, "made");
		count(reload.removed, "taken out");
		count(reload.read, "read again");
		if (reload.waiting.empty()) {
			return said.empty() ? "nothing changed" : said;
		}
		said += (said.empty() ? "nothing taken up" : "") + std::string("; waiting for a restart: ");
		for (size_t i = 0; i < reload.waiting.size(); ++i) {
			said += (i ? ", " : "") + reload.waiting[i];
		}
		return said;
	}

	void PropertiesSystem::addReloadable(std::string_view component, Reloadable reloadable) {
		reloadables()[std::string(component)] = std::move(reloadable);
	}

	void PropertiesSystem::applyProperties(ecss::EntityId entity, const Json::Value& properties) {
		if (entity == ecss::INVALID_ID || !properties.isMember("Properties")) {
			return;
		}

		ComponentRegistry::load(entity, properties["Properties"], LoadPhase::Direct);
	}

	void PropertiesSystem::fillTree(ecss::EntityId entity, const Json::Value& properties) {
		if (!properties.isObject()) {
			return;
		}

		if (properties.isMember("id")) {
			auto debugData = ECSHandler::registry().addComponent<DebugDataComponent>(entity);
			debugData->stringId = properties["id"].asString();
		}

		ECSHandler::registry().addComponent<ComponentsModule::AABBComponent>(entity);
		applyProperties(entity, properties);
		ECSHandler::registry().addComponent<IsDrawableComponent>(entity);
		ModelBinding::bind(entity);
		if (properties.isMember("Properties")) {
			ComponentRegistry::load(entity, properties["Properties"], LoadPhase::AfterBind);
		}

		if (properties.isMember("Children") && properties["Children"].isArray()) {
			for (auto element : properties["Children"]) {
				auto child = ECSHandler::registry().takeEntity();
				fillTree(child, element);
				Hierarchy::setParent(child, entity);
			}
		}
	}

	Json::Value PropertiesSystem::serializeEntity(ecss::EntityId entity) {
		Json::Value result = Json::objectValue;
		if (entity == ecss::INVALID_ID) {
			return result;
		}

		if (auto debugData = ECSHandler::registry().pinComponent<const DebugDataComponent>(entity)) {
			result["id"] = debugData->stringId;
		}

		ComponentRegistry::save(entity, result["Properties"]);

		const auto children = Hierarchy::children(entity);
		if (!children.empty()) {
			result["Children"] = Json::arrayValue;
			auto& childrenJson = result["Children"];
			for (auto node : children) {
				childrenJson.append(serializeEntity(node));
			}
		}

		return result;
	}

	bool isSnapshotEntity(ecss::EntityId id) {
		if (!ECSHandler::registry().pinComponent<const ModelComponent>(id)) {
			return false;
		}
		if (ECSHandler::registry().pinComponent<const CameraComponent>(id)) {
			return false;
		}
		if (ECSHandler::registry().pinComponent<const CascadeShadowComponent>(id)) {
			return false;
		}
		if (Hierarchy::parent(id) != ecss::INVALID_ID) {
			return false;
		}
		return true;
	}

	Json::Value PropertiesSystem::serializeWorldSnapshot(const Json::Value& request) {
		Json::Value root = Json::objectValue;

		const size_t maxEntities = (std::max)(1u, request.get("maxEntities", 512).asUInt());
		const uint32_t detailId = request.get("detailId", 0u).asUInt();

		Math::Vec3 camPos{};
		if (auto* camSys = ECSHandler::getSystem<SystemsModule::CameraSystem>()) {
			if (auto tc = ECSHandler::registry().pinComponent<const TransformComponent>(camSys->getCurrentCamera())) {
				camPos = tc->getPos(true);
			}
		}

		std::vector<std::pair<float, ecss::EntityId>> ranked;
		ranked.reserve(4096);
		for (const auto& [id, model, transform] : ECSHandler::registry().view<const ModelComponent, const TransformComponent>()) {
			if (!isSnapshotEntity(id)) {
				continue;
			}
			const float dist = Math::distanceSqr(camPos, transform->getPos(true));
			ranked.emplace_back(dist, id);
		}

		root["entityCount"] = static_cast<Json::UInt64>(ranked.size());
		root["fps"] = Engine::instance()->getFPS();
		root["backend"] = Render::graphicsBackendName(Render::activeGraphicsBackend());

		std::ranges::sort(ranked, [](const auto& a, const auto& b) { return a.first < b.first; });

		Json::Value entities = Json::arrayValue;
		const size_t count = (std::min)(maxEntities, ranked.size());
		for (size_t i = 0; i < count; ++i) {
			const ecss::EntityId id = ranked[i].second;
			auto transform = ECSHandler::registry().pinComponent<const TransformComponent>(id);
			auto modelComp = ECSHandler::registry().pinComponent<const ModelComponent>(id);
			if (!transform || !modelComp) {
				continue;
			}

			Json::Value entry = Json::objectValue;
			entry["id"] = static_cast<Json::UInt>(static_cast<uint32_t>(id));
			entry["model"] = modelComp->mPath;
			const auto pos = transform->getPos(true);
			entry["pos"] = Json::arrayValue;
			entry["pos"].append(pos.x);
			entry["pos"].append(pos.y);
			entry["pos"].append(pos.z);
			if (auto mat = ECSHandler::registry().pinComponent<const ComponentsModule::MaterialComponent>(id)) {
				entry["glass"] = mat->transparent;
				entry["opacity"] = mat->opacity;
			}
			entities.append(std::move(entry));
		}
		root["entities"] = std::move(entities);

		if (detailId != 0) {
			const ecss::EntityId detailEntity = static_cast<ecss::EntityId>(detailId);
			if (ECSHandler::registry().contains(detailEntity)) {
				root["detail"] = serializeEntity(detailEntity);
				root["detail"]["id"] = detailId;
			}
		}

		return root;
	}

	Json::Value PropertiesSystem::serializeEntities(const std::vector<ecss::EntityId>& entities) {
		Json::Value root = Json::objectValue;
		root["entities"] = Json::arrayValue;
		for (auto id : entities) {
			if (Hierarchy::parent(id) != ecss::INVALID_ID) {
				continue;
			}
			root["entities"].append(serializeEntity(id));
		}
		return root;
	}

	std::vector<ecss::EntityId> PropertiesSystem::loadEntities(const Json::Value& root) {
		std::vector<ecss::EntityId> ids;
		if (!root.isMember("entities") || !root["entities"].isArray()) {
			return ids;
		}
		for (const auto& element : root["entities"]) {
			auto entity = ECSHandler::registry().takeEntity();
			fillTree(entity, element);
			ids.push_back(entity);
		}
		return ids;
	}

	ecss::EntityId PropertiesSystem::spawnModel(const std::string& path, const Math::Vec3& pos, const Math::Vec3& scale, const Math::Vec3& rotate) {
		return spawnModelEntity(AssetsModule::ModelLoader::instance()->load(path), path, pos, scale, rotate);
	}

	ecss::EntityId PropertiesSystem::spawnSoon(const std::string& path, const Math::Vec3& pos, const Math::Vec3& scale, const Math::Vec3& rotate) {
		if (AssetsModule::ModelLoader::ready(path) || LoadProgress::on() || Clocks::stepped()) {
			return spawnModel(path, pos, scale, rotate);
		}
		std::error_code none;
		if (!Engine::instance()->isAlive() || path.empty() || !std::filesystem::is_regular_file(FileSystem::resolve(path), none)) {
			return ecss::INVALID_ID;
		}
		auto entity = spawnModelEntity(AssetsModule::AssetsManager::instance()->getAsset<AssetsModule::Model>(path), path, pos, scale, rotate);
		if (entity == ecss::INVALID_ID) {
			entity = standEntity(pos, scale, rotate);
			nameModel(entity, path);
		}
		const auto [coming, first] = modelsComing().try_emplace(path);
		coming->second.push_back(entity);
		if (first) {
			Tasks::run([path] {
				AssetsModule::ModelLoader::instance()->load(path);
				Tasks::runOn(Tasks::Thread::Main, [path] { modelCame(path); }, "Model came");
			}, Tasks::Priority::Normal, "Model read");
		}
		return entity;
	}

	ecss::EntityId PropertiesSystem::spawnModel(AssetsModule::Model* model, const std::string& path, const Math::Vec3& pos, const Math::Vec3& scale,
		const Math::Vec3& rotate) {
		return spawnModelEntity(model, path, pos, scale, rotate);
	}
}
