#include "PhysicsSystem.h"

#include <algorithm>
#include <atomic>
#include <mutex>
#include <numeric>
#include <optional>
#include <unordered_map>
#include <thread>

#include <Jolt/RegisterTypes.h>
#include <Jolt/Core/Factory.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/CapsuleShape.h>
#include <Jolt/Physics/Collision/Shape/MeshShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>

#include "debugModule/Profiler.h"
#include "assetsModule/modelModule/Model.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "propertiesModule/SceneEvents.h"
#include "systemsModule/Fields.h"
#include "systemsModule/Ground.h"
#include "systemsModule/TerrainCollider.h"
#include "systemsModule/WakeReached.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"

namespace SFE::SystemsModule {
	namespace {
		constexpr float kStep = 1.f / 60.f;

		// All there is but what only the walks meet.
		struct NotWalked final : JPH::ObjectLayerFilter {
			bool ShouldCollide(JPH::ObjectLayer layer) const override { return layer != PhysicsLayers::kWalked; }
		};

		// Jolt's allocator, factory and type registry are process-wide and set up once.
		void initJolt() {
			static std::once_flag once;
			std::call_once(once, [] {
				JPH::RegisterDefaultAllocator();
				JPH::Factory::sInstance = new JPH::Factory();
				JPH::RegisterTypes();
			});
		}

		// Jolt's scratch memory for a step: a stack of kTempBytes, and past that the heap. Jolt's own stack stops the
		// program when a step needs more than it has, which a heap of many bodies in contact can.
		class StackThenHeap final : public JPH::TempAllocator {
		public:
			explicit StackThenHeap(JPH::uint size) : mBase(static_cast<JPH::uint8*>(JPH::AlignedAllocate(size, JPH_RVECTOR_ALIGNMENT))), mSize(size) {}
			~StackThenHeap() override { JPH::AlignedFree(mBase); }

			void* Allocate(JPH::uint size) override {
				if (size == 0) {
					return nullptr;
				}
				const JPH::uint top = mTop + JPH::AlignUp(size, JPH_RVECTOR_ALIGNMENT);
				if (top > mSize) {
					return JPH::AlignedAllocate(size, JPH_RVECTOR_ALIGNMENT);
				}
				void* address = mBase + mTop;
				mTop = top;
				return address;
			}

			void Free(void* address, JPH::uint size) override {
				if (!address) {
					return;
				}
				const auto* at = static_cast<JPH::uint8*>(address);
				if (at < mBase || at >= mBase + mSize) {
					JPH::AlignedFree(address);
					return;
				}
				mTop -= JPH::AlignUp(size, JPH_RVECTOR_ALIGNMENT);
			}

		private:
			JPH::uint8* mBase = nullptr;
			JPH::uint mSize = 0;
			JPH::uint mTop = 0;
		};
		constexpr JPH::uint kTempBytes = 16 * 1024 * 1024;
		// What a world holds at most: bodies, pairs of them the broad phase finds close, and contacts. A heap of
		// litter has many more contacts than bodies, and a contact over the limit is dropped: what it held up falls
		// through.
		constexpr JPH::uint kMaxBodies = 65536;
		// Metres a second each second down, with no gravity field in the world.
		constexpr float kEarthGravity = 9.81f;
		constexpr JPH::uint kMaxBodyPairs = 65536;
		constexpr JPH::uint kMaxContacts = 65536;
		// How far round a static collider replaced what moves is woken (metres): what lay on it, or now lies in it.
		constexpr float kWake = 0.5f;

		// A model's finest level of detail where `world` puts it, as static mesh shapes. Cut into a grid of pieces by
		// where each triangle is, each its own shape built on its own thread: one shape over a big terrain takes
		// seconds to build.
		std::vector<JPH::ShapeRefC> meshShapes(const ModelComponent& model, const Math::Mat4& world) {
			JPH::VertexList vertices;
			JPH::IndexedTriangleList triangles;
			for (const auto* meshObject : model.getModel().meshes) {
				if (!meshObject) {
					continue;
				}
				const auto base = static_cast<JPH::uint32>(vertices.size());
				for (const auto& v : meshObject->mesh.vertices.read()) {
					const auto p = world * Math::Vec4{ v.position.x, v.position.y, v.position.z, 1.f };
					vertices.push_back(JPH::Float3(p.x, p.y, p.z));
				}
				const auto& indices = meshObject->mesh.indices;
				for (size_t i = 0; i + 2 < indices.size(); i += 3) {
					triangles.push_back(JPH::IndexedTriangle(base + indices[i], base + indices[i + 1], base + indices[i + 2], 0));
				}
			}
			if (triangles.empty()) {
				return {};
			}

			constexpr int kPieces = 8;
			float minX = vertices[0].x;
			float maxX = vertices[0].x;
			float minZ = vertices[0].z;
			float maxZ = vertices[0].z;
			for (const auto& v : vertices) {
				minX = (std::min)(minX, v.x);
				maxX = (std::max)(maxX, v.x);
				minZ = (std::min)(minZ, v.z);
				maxZ = (std::max)(maxZ, v.z);
			}
			const auto pieceOf = [&](const JPH::IndexedTriangle& triangle) {
				float cx = 0.f;
				float cz = 0.f;
				for (const auto index : triangle.mIdx) {
					cx += vertices[index].x;
					cz += vertices[index].z;
				}
				const int px = std::clamp(static_cast<int>((cx / 3.f - minX) / (maxX - minX + 1e-3f) * kPieces), 0, kPieces - 1);
				const int pz = std::clamp(static_cast<int>((cz / 3.f - minZ) / (maxZ - minZ + 1e-3f) * kPieces), 0, kPieces - 1);
				return pz * kPieces + px;
			};
			std::vector<JPH::IndexedTriangleList> pieces(kPieces * kPieces);
			for (const auto& triangle : triangles) {
				pieces[pieceOf(triangle)].push_back(triangle);
			}
			std::vector<JPH::ShapeRefC> shapes(pieces.size());
			std::vector<size_t> order(pieces.size());
			std::iota(order.begin(), order.end(), size_t{ 0 });
			SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t p) {
				if (pieces[p].empty()) {
					return;
				}
				// Only this piece's vertices, renumbered.
				std::unordered_map<JPH::uint32, JPH::uint32> remap;
				JPH::VertexList pieceVertices;
				for (auto& triangle : pieces[p]) {
					for (auto& index : triangle.mIdx) {
						const auto [it, added] = remap.try_emplace(index, static_cast<JPH::uint32>(pieceVertices.size()));
						if (added) {
							pieceVertices.push_back(vertices[index]);
						}
						index = it->second;
					}
				}
				JPH::MeshShapeSettings shape(std::move(pieceVertices), std::move(pieces[p]));
				const auto result = shape.Create();
				if (result.HasError()) {
					LogsModule::Logger::LOG_ERROR("mesh collider: %s", result.GetError().c_str());
					return;
				}
				shapes[p] = result.Get();
			});
			std::erase_if(shapes, [](const JPH::ShapeRefC& shape) { return !shape; });
			return shapes;
		}

		// How far below a heightfield's lowest and above its highest the bodies' ground can be laid anew later (Ground::relay),
		// metres: a deep pit's worth, for a hair of how finely its heights are kept.
		constexpr float kSpareGround = 8.f;

		// An entity's static collider: a heightfield's heights as a field (TerrainCollider; it stands unturned and
		// unscaled), a prop's mesh.
		std::vector<JPH::ShapeRefC> colliderShapes(const ecss::EntityId entity, const ModelComponent* model, const Math::Mat4& world) {
			if (const auto field = ECSHandler::registry().pinComponent<const ComponentsModule::HeightfieldComponent>(entity)) {
				const int n = field->samples;
				if (n >= 2 && field->heights && field->heights->size() >= static_cast<size_t>(n) * static_cast<size_t>(n)) {
					const float half = field->size * 0.5f;
					const Math::Vec3 corner{ world[3][0] - half, world[3][1], world[3][2] - half };
					if (auto shape = TerrainCollider::shape(*field->heights, n, field->size / static_cast<float>(n - 1), corner, kSpareGround)) {
						return { shape };
					}
				}
				LogsModule::Logger::LOG_ERROR("terrain collider: no height field, its mesh instead");
			}
			if (!model) {
				return {};
			}
			return meshShapes(*model, world);
		}

		// The static colliders of `entities` given to `physics` to take (replaceStatic), each where its render transform
		// puts it -- seeded for every entity of a scene by the time the scene is told of (PropertiesSystem::loadScene).
		// One with no collider is left out.
		void queueStatic(PhysicsSystem& physics, const std::vector<ecss::EntityId>& entities) {
			auto& registry = ECSHandler::registry();
			for (const auto entity : entities) {
				Math::Mat4 world{ 1.f };
				{
					const auto matrix = registry.pinComponent<const ComponentsModule::TransformMatComp>(entity);
					if (!matrix) {
						continue;
					}
					world = matrix->mTransform;
				}
				if (auto shapes = PhysicsSystem::staticShapes(entity, world); !shapes.empty()) {
					physics.replaceStatic(entity, std::move(shapes));
				}
			}
		}

		// The entities of `candidates` that stand in a world as static colliders, in the one order every way of taking them
		// lays them: what has a model -- with a collider, or drawing a heightfield -- by id, then the heightfields no model
		// draws, by id. A scene told of after a world is made then lays what one there before it would, body for body.
		std::vector<ecss::EntityId> staticOrder(const std::vector<ecss::EntityId>& candidates) {
			auto& registry = ECSHandler::registry();
			std::vector<ecss::EntityId> modelled;
			std::vector<ecss::EntityId> fields;
			for (const auto entity : candidates) {
				if (!registry.hasComponent<ComponentsModule::TransformMatComp>(entity)) {
					continue;
				}
				const bool field = registry.hasComponent<ComponentsModule::HeightfieldComponent>(entity);
				if (const auto model = registry.pinComponent<const ModelComponent>(entity)) {
					if (model->collider || field) {
						modelled.push_back(entity);
					}
				}
				else if (field) {
					fields.push_back(entity);
				}
			}
			std::ranges::sort(modelled);
			std::ranges::sort(fields);
			modelled.insert(modelled.end(), fields.begin(), fields.end());
			return modelled;
		}
	}

	PhysicsSystem::PhysicsSystem()
		: PhysicsSystem((std::max)(1, static_cast<int>(std::thread::hardware_concurrency()) / 2 - 1), Tasks::Priority::Normal) {}

	PhysicsSystem::PhysicsSystem(const int threads, const Tasks::Priority priority) {
		initJolt();
		mTempAllocator = std::make_unique<StackThenHeap>(kTempBytes);
		mJobs = std::make_unique<Tasks::JoltJobs>(JPH::cMaxPhysicsJobs, JPH::cMaxPhysicsBarriers, threads + 1, priority);
		mWorld = std::make_unique<JPH::PhysicsSystem>();
		mWorld->Init(kMaxBodies, 0, kMaxBodyPairs, kMaxContacts, mBroadPhase, mObjectVsBroadPhase, mObjectPairs);
		mWorld->SetGravity({ 0.f, -kEarthGravity, 0.f });
		// Each step listener (a vehicle: its wheels met) a job of its own, so the vehicles go side by side.
		auto settings = mWorld->GetPhysicsSettings();
		settings.mStepListenersBatchSize = 1;
		mWorld->SetPhysicsSettings(settings);
		addStaticColliders();
		mWorld->OptimizeBroadPhase();

		// Take what is there (above), and listen for what is loaded after, the same way: replaceStatic, in the same order
		// (staticOrder). A scene loaded before the world first steps -- a game loading its scene once its systems are made --
		// is laid in at once, on the main thread, for whatever is made on it next; one loaded after goes in between two
		// steps, at the start of the next update. The capsule sources are asked again with it: what stands may have come
		// with the scene.
		PropertiesModule::onSceneLoaded(this, [this](const PropertiesModule::SceneLoaded& scene) {
			std::unique_lock lock(mStepping);
			const bool atOnce = !mStepped.load(std::memory_order_relaxed);
			if (!atOnce) {
				lock.unlock();
			}
			queueStatic(*this, staticOrder(scene.entities));
			std::optional<std::vector<JPH::ShapeRefC>> capsules;
			if (!mCapsuleSources.empty()) {
				capsules = capsuleShapes();
			}
			if (atOnce) {
				swapStatic();
				if (capsules) {
					placeCapsules(std::move(*capsules));
				}
				mWorld->OptimizeBroadPhase();
			}
			else if (capsules) {
				std::lock_guard replaced(mReplacedMutex);
				mReplacedCapsules = std::move(*capsules);
			}
		});
		// Land laid anew: in with the finer ground asked for, each in its turn. A field whose collider is not in the world yet is
		// built with its heights as they are by then.
		Ground::onRelaid(this, [this](const Ground::Relaid& relaid) {
			FineGround given;
			given.relaid = std::make_shared<const Ground::Relaid>(relaid);
			std::lock_guard lock(mFineMutex);
			mFineGiven.push_back(std::move(given));
		});
	}

	PhysicsSystem::~PhysicsSystem() {
		// Told of no scene once it is going, made by a SystemManager or not, nor of the land.
		PropertiesModule::forgetSceneListeners(this);
		Ground::onRelaid(this, {});
	}

	const JPH::ObjectVsBroadPhaseLayerFilter& PhysicsSystem::broadPhaseFilter() const {
		return mObjectVsBroadPhase;
	}

	const JPH::ObjectLayerPairFilter& PhysicsSystem::layerPairFilter() const {
		return mObjectPairs;
	}

	void PhysicsSystem::addStepCallback(std::function<void(float)> callback, const StepTurn turn) {
		std::lock_guard lock(mStepCallbacksMutex);
		mNewStepCallbacks.emplace_back(turn, std::move(callback));
	}

	PhysicsSystem::Hold::Hold(PhysicsSystem& physics) : mHolds(physics.mHolds) {
		// Told first, then the update being made waited for: the next one sees it.
		mHolds->fetch_add(1, std::memory_order_acq_rel);
		std::shared_lock made(physics.mUpdating);
	}

	void PhysicsSystem::update(float dt) {
		const std::unique_lock updating(mUpdating);
		// From here on the world steps, and a scene loaded after goes in through replaceStatic; one being laid in at once
		// (the constructor's listener) is finished first.
		if (!mStepped.load(std::memory_order_acquire)) {
			std::lock_guard lock(mStepping);
			mStepped.store(true, std::memory_order_release);
		}
		{
			// The world's gravity, from its gravity fields (FieldComponent, docs/primitives.md: Fields) at its middle: a
			// uniform field whole; with none, the Earth's. Every body falls the same way (Jolt has one gravity a world).
			const auto g = Fields::any(Fields::Role::Gravity) ? Fields::at(Fields::Role::Gravity, { 0.f, 0.f, 0.f })
				: Math::Vec3{ 0.f, -kEarthGravity, 0.f };
			if (mWorld->GetGravity() != JPH::Vec3(g.x, g.y, g.z)) {
				mWorld->SetGravity({ g.x, g.y, g.z });
			}
		}
		{
			SFE_PROFILE_ZONE("Physics swap static");
			swapStatic();
		}
		{
			SFE_PROFILE_ZONE("Physics swap fine");
			swapFine();
		}
		{
			std::lock_guard lock(mStepCallbacksMutex);
			for (auto& [turn, callback] : mNewStepCallbacks) {
				(turn == StepTurn::First ? mFirstStepCallbacks : turn == StepTurn::Last ? mLastStepCallbacks : mStepCallbacks).push_back(std::move(callback));
			}
			mNewStepCallbacks.clear();
		}
		// Held between two steps (Hold): the ground laid above is in, and nothing moves.
		if (mHolds->load(std::memory_order_acquire) > 0) {
			return;
		}
		// A long frame (a hitch, a breakpoint) is not replayed in full: the world just runs slow for a moment.
		mAccumulated = (std::min)(mAccumulated + dt, kStep * 4.f);
		const double now = Clocks::simulation();
		while (mAccumulated >= kStep) {
			// What is left over after this step is time the world has not reached yet.
			mStepTime = now - (mAccumulated - kStep);
			const double started = Engine::clockSeconds();
			for (const auto& callback : mFirstStepCallbacks) {
				callback(kStep);
			}
			for (const auto& callback : mStepCallbacks) {
				callback(kStep);
			}
			// What a body going fast reaches in the step, awake as the step begins, its joints with it (WakeReached.h).
			{
				SFE_PROFILE_ZONE("Physics wake reached");
				wakeReached(*mWorld, kStep);
			}
			// What meets the bodies as the step begins with them, after all that moves, makes, takes away or wakes them.
			for (const auto& callback : mLastStepCallbacks) {
				callback(kStep);
			}
			{
				SFE_PROFILE_ZONE("Jolt step");
				mWorld->Update(kStep, 1, mTempAllocator.get(), mJobs.get());
			}
			mStandsMoved.clear();
			mAccumulated -= kStep;
			const float ms = static_cast<float>((Engine::clockSeconds() - started) * 1000.0);
			mStepMs.store(mStepMs.load(std::memory_order_relaxed) * 0.95f + ms * 0.05f, std::memory_order_relaxed);
			mBodyCount.store(mWorld->GetNumBodies(), std::memory_order_relaxed);
			mActiveCount.store(mWorld->GetNumActiveBodies(JPH::EBodyType::RigidBody), std::memory_order_relaxed);
		}
	}

	std::optional<float> PhysicsSystem::castRay(const Math::Vec3& from, const Math::Vec3& direction) const {
		JPH::RRayCast ray{ JPH::RVec3(from.x, from.y, from.z), JPH::Vec3(direction.x, direction.y, direction.z) };
		JPH::RayCastResult hit;
		if (mWorld->GetNarrowPhaseQuery().CastRay(ray, hit, {}, NotWalked{})) {
			return hit.mFraction;
		}
		return std::nullopt;
	}

	std::optional<float> PhysicsSystem::castWalk(const Math::Vec3& from, const Math::Vec3& direction) const {
		JPH::RRayCast ray{ JPH::RVec3(from.x, from.y, from.z), JPH::Vec3(direction.x, direction.y, direction.z) };
		JPH::RayCastResult hit;
		if (mWorld->GetNarrowPhaseQuery().CastRay(ray, hit, {}, PhysicsLayers::Walk{}, PhysicsLayers::WalkBodies{})) {
			return hit.mFraction;
		}
		return std::nullopt;
	}

	void PhysicsSystem::addStaticColliders() {
		// The heightfields, and the props set in the scene with a collider: taken as a scene loaded later is (the
		// constructor's listener), from every entity with a render transform, in the same order (staticOrder: the models'
		// bodies first, then the heightfields drawn by no model of their own), and laid in at once, as nothing steps a
		// world still being made.
		std::vector<ecss::EntityId> entities;
		for (const auto& [id, matrix] : ECSHandler::registry().view<const ComponentsModule::TransformMatComp>()) {
			if (matrix) {
				entities.push_back(id);
			}
		}
		queueStatic(*this, staticOrder(entities));
		swapStatic();
	}

	std::vector<JPH::ShapeRefC> PhysicsSystem::staticShapes(ecss::EntityId entity, const Math::Mat4& world) {
		auto& registry = ECSHandler::registry();
		const bool field = registry.hasComponent<ComponentsModule::HeightfieldComponent>(entity);
		const auto model = registry.pinComponent<const ModelComponent>(entity);
		if (!field && !(model && model->collider)) {
			return {};
		}
		return colliderShapes(entity, model ? model.get() : nullptr, world);
	}

	void PhysicsSystem::setFineGround(const int x, const int z, const int cells, JPH::ShapeRefC field, const JPH::AABox& lower) {
		std::lock_guard lock(mFineMutex);
		mFineGiven.push_back({ x, z, cells, std::move(field), lower });
	}

	void PhysicsSystem::setFineHeights(const int x, const int z, const int u, const int v, const int width, const int height, std::vector<float> heights) {
		std::lock_guard lock(mFineMutex);
		mFineGiven.push_back({ x, z, 0, nullptr, {}, u, v, width, height, std::move(heights) });
	}

	namespace {
		// A body added to `bodies` as `settings` say, or none where the world is full: said once a time it fills, so a
		// collider left out is known. A body that was never made (an invalid id kept) was taken for one later, its shape
		// asked for and read through nothing.
		JPH::BodyID addOrSay(JPH::BodyInterface& bodies, const JPH::PhysicsSystem& world, const JPH::BodyCreationSettings& settings, const char* what) {
			const auto id = bodies.CreateAndAddBody(settings, JPH::EActivation::DontActivate);
			static std::atomic<bool> said{ false };
			if (id.IsInvalid()) {
				if (!said.exchange(true)) {
					LogsModule::Logger::LOG_ERROR("physics: the world is full (%u bodies): %s left out", world.GetNumBodies(), what);
				}
			}
			else {
				said.store(false);
			}
			return id;
		}
	}

	void PhysicsSystem::noteTerrain(const ecss::EntityId entity, const std::vector<JPH::ShapeRefC>& shapes, const std::vector<JPH::BodyID>& made) {
		if (entity == mTerrainEntity) {
			// Built anew, or gone: its finer ground lay on what stood there before.
			dropFine();
			mTerrainEntity = ecss::INVALID_ID;
			mTerrainBody = {};
			mTerrainShape = nullptr;
		}
		for (size_t k = 0; k < shapes.size() && k < made.size(); ++k) {
			if (TerrainCollider::field(*shapes[k])) {
				mTerrainEntity = entity;
				mTerrainBody = made[k];
				mTerrainShape = shapes[k];
			}
		}
	}

	void PhysicsSystem::dropFine() {
		auto& bodies = mWorld->GetBodyInterface();
		for (const auto& [place, fine] : mFine) {
			bodies.RemoveBody(fine.body);
			bodies.DestroyBody(fine.body);
		}
		mFine.clear();
	}

	JPH::AABox PhysicsSystem::relayTerrain(JPH::HeightFieldShape& field, const TerrainCollider::Grid& grid, const Ground::Relaid& relaid) {
		auto& bodies = mWorld->GetBodyInterface();
		int x0 = relaid.x;
		int z0 = relaid.z;
		int x1 = relaid.x + relaid.width - 1;
		int z1 = relaid.z + relaid.depth - 1;
		const auto cellOf = [](const uint64_t place) { return std::pair{ static_cast<int>(static_cast<uint32_t>(place >> 32)), static_cast<int>(static_cast<uint32_t>(place)) }; };
		// The finer ground lying on it goes, and the land is whole again where that was cut in.
		for (auto it = mFine.begin(); it != mFine.end();) {
			const auto [x, z] = cellOf(it->first);
			const auto fine = it->second;
			if (!relaid.under(x, z, fine.cells)) {
				++it;
				continue;
			}
			bodies.RemoveBody(fine.body);
			bodies.DestroyBody(fine.body);
			x0 = (std::min)(x0, x);
			z0 = (std::min)(z0, z);
			x1 = (std::max)(x1, x + fine.cells);
			z1 = (std::max)(z1, z + fine.cells);
			it = mFine.erase(it);
		}
		const auto moved = TerrainCollider::relay(field, grid, x0, z0, x1 - x0 + 1, z1 - z0 + 1, *relaid.now, *mTempAllocator);
		// What stays beside it cut again: its edge's samples may have been given back with those.
		for (const auto& [place, fine] : mFine) {
			if (const auto [x, z] = cellOf(place); x <= x1 && x + fine.cells >= x0 && z <= z1 && z + fine.cells >= z0) {
				TerrainCollider::cut(field, grid, x, z, fine.cells, *mTempAllocator);
			}
		}
		// Its shape's middle where it was: a body is moved by how far that went.
		bodies.NotifyShapeChanged(mTerrainBody, mTerrainShape->GetCenterOfMass(), false, JPH::EActivation::DontActivate);
		return moved;
	}

	void PhysicsSystem::swapFine() {
		std::vector<FineGround> given;
		{
			std::lock_guard lock(mFineMutex);
			given.swap(mFineGiven);
		}
		auto* field = mTerrainShape ? TerrainCollider::field(*mTerrainShape) : nullptr;
		if (given.empty() || !field) {
			return;
		}
		const auto grid = TerrainCollider::gridOf(*mTerrainShape);
		auto& bodies = mWorld->GetBodyInterface();
		// What lay on ground that moved is woken, round each place on its own: one box round all would take in all
		// between them.
		const auto wake = [&](JPH::AABox box) {
			mStandsMoved.push_back(box);
			box.ExpandBy(JPH::Vec3::sReplicate(kWake));
			bodies.ActivateBodiesInAABox(box, JPH::BroadPhaseLayerFilter{}, JPH::ObjectLayerFilter{});
		};
		bool cut = false;
		for (const auto& ground : given) {
			if (ground.relaid) {
				if (ground.relaid->entity == mTerrainEntity && ground.relaid->samples == grid.n) {
					if (const auto moved = relayTerrain(*field, grid, *ground.relaid); moved.IsValid()) {
						wake(moved);
					}
					cut = true;
				}
				continue;
			}
			const uint64_t place = static_cast<uint64_t>(static_cast<uint32_t>(ground.x)) << 32 | static_cast<uint32_t>(ground.z);
			JPH::BodyID id;
			if (ground.field) {
				const auto [found, fresh] = mFine.try_emplace(place);
				if (fresh) {
					JPH::BodyCreationSettings body(ground.field, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::EMotionType::Static, kStatic);
					body.mCollisionGroup.SetGroupID(TerrainCollider::kGroup);
					found->second = { addOrSay(bodies, *mWorld, body, "a finer piece of the ground"), ground.cells };
					// None made, the coarse ground stays whole under it, and it is asked for again with the next given.
					if (found->second.body.IsInvalid()) {
						mFine.erase(found);
						continue;
					}
					TerrainCollider::cut(*field, grid, ground.x, ground.z, ground.cells, *mTempAllocator);
					cut = true;
				}
				else {
					bodies.SetShape(found->second.body, ground.field, false, JPH::EActivation::DontActivate);
				}
				id = found->second.body;
				if (ground.lower.IsValid()) {
					wake(ground.lower);
				}
			}
			else if (const auto found = mFine.find(place); found != mFine.end()) {
				const auto body = found->second.body;
				const auto moved = TerrainCollider::setHeights(*bodies.GetShape(body), ground.u, ground.v, ground.width, ground.height,
					ground.heights, *mTempAllocator);
				bodies.NotifyShapeChanged(body, JPH::Vec3::sZero(), false, JPH::EActivation::DontActivate);
				if (moved.IsValid()) {
					id = body;
					wake(moved);
				}
			}
			// What rests there meets it anew, not as it met what was there before.
			if (!id.IsInvalid()) {
				bodies.InvalidateContactCache(id);
			}
		}
		if (cut) {
			bodies.InvalidateContactCache(mTerrainBody);
		}
	}

	void PhysicsSystem::replaceStatic(ecss::EntityId entity, std::vector<JPH::ShapeRefC> shapes) {
		std::lock_guard lock(mReplacedMutex);
		mReplaced.emplace_back(entity, std::move(shapes));
	}

	void PhysicsSystem::swapStatic() {
		std::vector<std::pair<ecss::EntityId, std::vector<JPH::ShapeRefC>>> replaced;
		std::optional<std::vector<JPH::ShapeRefC>> capsules;
		{
			std::lock_guard lock(mReplacedMutex);
			replaced.swap(mReplaced);
			capsules.swap(mReplacedCapsules);
		}
		if (replaced.empty() && !capsules) {
			return;
		}
		auto& bodies = mWorld->GetBodyInterface();
		// The bodies stand at the world's origin, their shapes where they are; a shape's own bounds are about its centre of mass.
		JPH::AABox changed;
		const auto change = [&changed](const JPH::Shape& shape) {
			changed.Encapsulate(shape.GetWorldSpaceBounds(JPH::Mat44::sTranslation(shape.GetCenterOfMass()), JPH::Vec3::sReplicate(1.f)));
		};
		for (auto& [entity, shapes] : replaced) {
			auto& made = mStatic[entity];
			for (const auto id : made) {
				change(*bodies.GetShape(id));
			}
			if (!made.empty()) {
				bodies.RemoveBodies(made.data(), static_cast<int>(made.size()));
				bodies.DestroyBodies(made.data(), static_cast<int>(made.size()));
				made.clear();
			}
			for (const auto& shape : shapes) {
				change(*shape);
				JPH::BodyCreationSettings body(shape, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::EMotionType::Static, kStatic);
				if (TerrainCollider::isGround(*shape)) {
					body.mCollisionGroup.SetGroupID(TerrainCollider::kGroup);
				}
				if (const auto id = addOrSay(bodies, *mWorld, body, "a static collider"); !id.IsInvalid()) {
					made.push_back(id);
				}
			}
			noteTerrain(entity, made.size() == shapes.size() ? shapes : std::vector<JPH::ShapeRefC>{}, made);
			if (made.empty()) {
				mStatic.erase(entity);
			}
		}
		// The capsules asked for anew (a scene loaded after the world stepped) stand in for the ones before.
		if (capsules) {
			for (const auto id : mCapsuleBodies) {
				change(*bodies.GetShape(id));
			}
			for (const auto& shape : *capsules) {
				if (shape) {
					change(*shape);
				}
			}
			placeCapsules(std::move(*capsules));
		}
		// What lay on a prop taken away falls, and what a prop is put down on is pushed out of it.
		if (changed.IsValid()) {
			mStandsMoved.push_back(changed);
			changed.ExpandBy(JPH::Vec3::sReplicate(kWake));
			bodies.ActivateBodiesInAABox(changed, JPH::BroadPhaseLayerFilter{}, JPH::ObjectLayerFilter{});
		}
	}

	void PhysicsSystem::addStaticCapsules(std::function<void(std::vector<StaticCapsule>&)> source) {
		mCapsuleSources.push_back(std::move(source));
		std::unique_lock lock(mStepping);
		if (!mStepped.load(std::memory_order_relaxed)) {
			// Nothing steps the world yet: in at once, for whatever is made on it next.
			placeCapsules(capsuleShapes());
			mWorld->OptimizeBroadPhase();
			return;
		}
		lock.unlock();
		auto shapes = capsuleShapes();
		std::lock_guard replaced(mReplacedMutex);
		mReplacedCapsules = std::move(shapes);
	}

	std::vector<JPH::ShapeRefC> PhysicsSystem::capsuleShapes() const {
		// Whatever else stands in the world: an application reports upright capsules -- tree trunks, boulders -- and they
		// are batched into static compounds here. A body each would be far more than a world takes.
		std::vector<StaticCapsule> capsules;
		for (const auto& source : mCapsuleSources) {
			source(capsules);
		}
		if (!capsules.empty()) {
			// Grouped by where they stand, so one compound holds neighbours and its bounds stay tight.
			constexpr float kGroupMetres = 64.f;
			std::unordered_map<int64_t, std::vector<const StaticCapsule*>> groups;
			for (const auto& capsule : capsules) {
				const int64_t gx = static_cast<int64_t>(std::floor(capsule.base.x / kGroupMetres));
				const int64_t gz = static_cast<int64_t>(std::floor(capsule.base.z / kGroupMetres));
				groups[(gx << 32) ^ (gz & 0xffffffff)].push_back(&capsule);
			}
			std::vector<std::vector<const StaticCapsule*>> cells;
			cells.reserve(groups.size());
			for (auto& [key, group] : groups) {
				cells.push_back(std::move(group));
			}
			std::vector<JPH::ShapeRefC> shapes(cells.size());
			std::vector<size_t> order(cells.size());
			std::iota(order.begin(), order.end(), size_t{ 0 });
			SFE::Tasks::forEach(order.begin(), order.end(), [&](const size_t index) {
				JPH::StaticCompoundShapeSettings compound;
				for (const auto* capsule : cells[index]) {
					const float radius = capsule->radius;
					const float halfHeight = (std::max)(capsule->height * 0.5f - radius, 0.01f);
					JPH::Ref<JPH::CapsuleShape> shape = new JPH::CapsuleShape(halfHeight, radius);
					shape->SetUserData(capsule->user);
					compound.AddShape(JPH::Vec3(capsule->base.x, capsule->base.y + halfHeight + radius, capsule->base.z), JPH::Quat::sIdentity(), shape);
				}
				if (compound.mSubShapes.empty()) {
					return;
				}
				const auto result = compound.Create();
				if (result.HasError()) {
					LogsModule::Logger::LOG_ERROR("static capsules: %s", result.GetError().c_str());
					return;
				}
				shapes[index] = result.Get();
			});
			return shapes;
		}
		return {};
	}

	void PhysicsSystem::placeCapsules(std::vector<JPH::ShapeRefC> shapes) {
		auto& bodies = mWorld->GetBodyInterface();
		if (!mCapsuleBodies.empty()) {
			bodies.RemoveBodies(mCapsuleBodies.data(), static_cast<int>(mCapsuleBodies.size()));
			bodies.DestroyBodies(mCapsuleBodies.data(), static_cast<int>(mCapsuleBodies.size()));
			mCapsuleBodies.clear();
		}
		for (const auto& shape : shapes) {
			if (shape) {
				JPH::BodyCreationSettings body(shape, JPH::RVec3::sZero(), JPH::Quat::sIdentity(), JPH::EMotionType::Static, kStatic);
				if (const auto id = addOrSay(bodies, *mWorld, body, "a static capsule"); !id.IsInvalid()) {
					mCapsuleBodies.push_back(id);
				}
			}
		}
	}
}
