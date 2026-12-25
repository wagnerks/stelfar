#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <vector>

#include "EngineTestFixture.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/Terrain.h"
#include "componentsModule/HeightfieldComponent.h"
#include "componentsModule/FieldComponent.h"
#include "componentsModule/Hierarchy.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/TransformComponent.h"
#include "propertiesModule/PropertiesSystem.h"
#include "propertiesModule/SceneEvents.h"
#include "systemsModule/Ground.h"
#include "systemsModule/TerrainCollider.h"
#include "systemsModule/systems/PhysicsSystem.h"

#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Body/BodyLock.h>
#include <Jolt/Physics/Collision/CastResult.h>
#include <Jolt/Physics/Collision/NarrowPhaseQuery.h>
#include <Jolt/Physics/Collision/RayCast.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/StaticCompoundShape.h>

namespace SFE::EngineTests {
	namespace {
		// Where the cube stands: far from anything another test puts in the world.
		constexpr float kAt = 2000.f;

		// A scene of one cube at (kAt, 0, kAt), its triangles a static collider, under a root of nothing else.
		std::filesystem::path writeCubeScene() {
			Json::Value cube;
			cube["id"] = "cube";
			auto& transform = cube["Properties"]["TransformComponent"];
			for (const float v : { kAt, 0.f, kAt }) {
				transform["Pos"].append(v);
			}
			for (int i = 0; i < 3; ++i) {
				transform["Scale"].append(1.f);
			}
			cube["Properties"]["ModelComponent"]["ModelPath"] = "models/cube.fbx";
			cube["Properties"]["ModelComponent"]["Collider"] = true;
			Json::Value scene;
			scene["id"] = "scene";
			scene["Children"].append(cube);
			const auto path = std::filesystem::temp_directory_path() / "sfe_physics_scene_test.json";
			std::ofstream out(path);
			out << scene.toStyledString();
			return path;
		}

		// Whether a ray straight down through where the cube stands meets anything in `world`; and the same a kilometre to
		// the side, where nothing does.
		bool hitsTheCube(const SystemsModule::PhysicsSystem& world) {
			return world.castRay({ kAt, 500.f, kAt }, { 0.f, -1000.f, 0.f }).has_value();
		}
		bool hitsBesideIt(const SystemsModule::PhysicsSystem& world) {
			return world.castRay({ kAt + 1000.f, 500.f, kAt }, { 0.f, -1000.f, 0.f }).has_value();
		}

		// Where a heightfield stands, far from anything else: 17 samples over 32 m, a tilted plane, at (kFieldAt, 1, kFieldAt).
		constexpr float kFieldAt = 3000.f;
		constexpr int kFieldSamples = 17;
		constexpr float kFieldSize = 32.f;
		// How near the collider's height is to the field's: Jolt keeps the heights in 8 bits a block of 2 x 2 cells
		// (TerrainCollider.cpp), 1.2 m of this plane over a block, so a few millimetres -- the tolerance the game's
		// TerrainCollider tests hold the same collider to.
		constexpr float kFieldHeightNear = 0.008f;
		std::shared_ptr<const std::vector<float>> fieldHeights() {
			std::vector<float> heights(static_cast<size_t>(kFieldSamples) * kFieldSamples);
			const float step = kFieldSize / static_cast<float>(kFieldSamples - 1);
			for (int j = 0; j < kFieldSamples; ++j) {
				for (int i = 0; i < kFieldSamples; ++i) {
					const float x = -kFieldSize * 0.5f + static_cast<float>(i) * step;
					const float z = -kFieldSize * 0.5f + static_cast<float>(j) * step;
					heights[static_cast<size_t>(j) * kFieldSamples + i] = 0.1f * x + 0.2f * z + 1.f;
				}
			}
			return std::make_shared<const std::vector<float>>(std::move(heights));
		}

		// Where a ray straight down at (x, z) first meets something in `world`: the height there, if anything.
		std::optional<float> groundUnder(const SystemsModule::PhysicsSystem& world, const float x, const float z) {
			const auto hit = world.castRay({ x, 50.f, z }, { 0.f, -100.f, 0.f });
			if (!hit) {
				return std::nullopt;
			}
			return 50.f - 100.f * *hit;
		}

		// Where the order test's colliders stand, far from anything another test puts in the world, and how far round.
		constexpr float kOrderAt = 4000.f;
		constexpr float kOrderReach = 40.f;

		// A static body of a world: the kind of its shape, whether that is a heightfield's field, and its bounds in the world
		// -- where it stands. Not the shape's own bounds: those are round its centre of mass, which for a field (a shape
		// moved to where the field lies, its body at the world's origin, PhysicsSystem.cpp) is not that origin.
		struct Laid {
			JPH::EShapeSubType type{};
			bool field = false;
			JPH::AABox bounds;
		};
		// The static bodies of `physics` within kOrderReach of (kOrderAt, kOrderAt), in the order of their ids: the order
		// they were made in.
		std::vector<Laid> laidAtTheOrderTest(SystemsModule::PhysicsSystem& physics) {
			JPH::BodyIDVector ids;
			physics.world().GetBodies(ids);
			std::sort(ids.begin(), ids.end());
			std::vector<Laid> laid;
			auto& bodies = physics.world().GetBodyInterface();
			for (const auto& id : ids) {
				const auto shape = bodies.GetShape(id);
				if (!shape) {
					continue;
				}
				const auto bounds = shape->GetWorldSpaceBounds(bodies.GetCenterOfMassTransform(id), JPH::Vec3::sReplicate(1.f));
				const auto centre = bounds.GetCenter();
				if (std::abs(centre.GetX() - kOrderAt) > kOrderReach || std::abs(centre.GetZ() - kOrderAt) > kOrderReach) {
					continue;
				}
				laid.push_back({ shape->GetSubType(), SystemsModule::TerrainCollider::field(*shape) != nullptr, bounds });
			}
			return laid;
		}
	}

	// A scene loaded once the engine is up stands in the physics as static colliders, by the rule every system goes by --
	// take what is there, listen for what is loaded after: at once in a world that has not stepped, taken from the
	// registry by one made after, and by the next frame in the engine's, which has stepped (replaceStatic). Its
	// bodies and entities are taken out after.
	TEST(Physics, StaticCollidersFromALoadedScene) {
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_NE(physics, nullptr);
		// The engine's world has stepped, whatever ran before.
		step();
		ASSERT_FALSE(hitsTheCube(*physics)) << "something stands where the cube goes";

		std::vector<ecss::EntityId> loaded;
		// Taken out however the test ends, unless its own last checks did it: the bodies first -- an entity destroyed leaves
		// its own standing, as nothing tells the physics of it -- then the entities, as reloadScene takes them out.
		const auto takeBodiesOut = [&] {
			for (const auto entity : loaded) {
				physics->replaceStatic(entity, {});
			}
			step();
		};
		const auto takeEntitiesOut = [&] {
			ECSHandler::destroyEntities(loaded);
			step();
			loaded.clear();
		};
		const Finally takeOut([&] {
			if (!loaded.empty()) {
				takeBodiesOut();
				takeEntitiesOut();
			}
		});
		{
			// A world no SystemManager steps, made before the scene is loaded: nothing has stepped it.
			SystemsModule::PhysicsSystem unstepped;
			ASSERT_FALSE(hitsTheCube(unstepped));

			const auto path = writeCubeScene();
			const auto root = PropertiesModule::PropertiesSystem::loadScene(path.string());
			std::filesystem::remove(path);
			loaded = Hierarchy::descendants(root);
			loaded.insert(loaded.begin(), root);
			ASSERT_EQ(loaded.size(), 2u) << "the scene did not load";

			EXPECT_TRUE(hitsTheCube(unstepped)) << "not laid in at once in a world that has not stepped";
			EXPECT_FALSE(hitsBesideIt(unstepped));
			EXPECT_FALSE(hitsTheCube(*physics)) << "laid in at once in a world that steps, not between two of its steps";

			// And one made once the scene is there takes it from the registry.
			SystemsModule::PhysicsSystem later;
			EXPECT_TRUE(hitsTheCube(later)) << "not taken from what the registry held when the world was made";
		}

		step();
		EXPECT_TRUE(hitsTheCube(*physics)) << "not in the engine's world by the next frame";
		EXPECT_FALSE(hitsBesideIt(*physics));

		takeBodiesOut();
		EXPECT_FALSE(hitsTheCube(*physics)) << "its bodies outlived it";
		takeEntitiesOut();
	}

	// A heightfield collides with no model to draw it, by the same rule as the scenes' colliders: taken by a world made
	// once it is there, a field of its heights (TerrainCollider) where its transform puts it, the height the field's
	// triangles have there; and by the engine's world, which has stepped, when it is told of it as a scene
	// loaded after it, by the next frame.
	TEST(Physics, AHeightfieldCollidesWithoutAModel) {
		auto& registry = ECSHandler::registry();
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_NE(physics, nullptr);
		step();
		ASSERT_FALSE(groundUnder(*physics, kFieldAt + 3.f, kFieldAt + 5.f)) << "something stands where the heightfield goes";

		const auto entity = registry.takeEntity();
		const Finally takeOut([&] {
			physics->replaceStatic(entity, {});
			step();
			ECSHandler::destroyEntity(entity);
			step();
		});
		registry.addComponent<TransformComponent>(entity, entity);
		if (auto transform = registry.pinComponent<TransformComponent>(entity)) {
			transform->setPos({ kFieldAt, 1.f, kFieldAt });
		}
		const auto heights = fieldHeights();
		registry.addComponent<ComponentsModule::HeightfieldComponent>(entity, ComponentsModule::HeightfieldComponent{ kFieldSamples, kFieldSize, heights, 1 });
		step(3);
		Math::Mat4 world{ 1.f };
		{
			const auto matrix = registry.pinComponent<const ComponentsModule::TransformMatComp>(entity);
			ASSERT_TRUE(matrix) << "no render transform";
			world = matrix->mTransform;
		}
		ASSERT_FALSE(registry.hasComponent<ModelComponent>(entity));
		const float expected = 1.f + AssetsModule::heightfieldHeight(*heights, kFieldSamples, kFieldSize, 3.f, 5.f);

		const auto shapes = SystemsModule::PhysicsSystem::staticShapes(entity, world);
		ASSERT_EQ(shapes.size(), 1u);
		EXPECT_NE(SystemsModule::TerrainCollider::field(*shapes[0]), nullptr) << "not a field of its heights";
		{
			SystemsModule::PhysicsSystem later;
			const auto ground = groundUnder(later, kFieldAt + 3.f, kFieldAt + 5.f);
			ASSERT_TRUE(ground) << "not taken from what the registry held when the world was made";
			EXPECT_NEAR(*ground, expected, kFieldHeightNear);
		}
		EXPECT_FALSE(groundUnder(*physics, kFieldAt + 3.f, kFieldAt + 5.f)) << "taken by a world nothing told of it";

		PropertiesModule::emitSceneLoaded({ "", entity, { entity } });
		step();
		const auto ground = groundUnder(*physics, kFieldAt + 3.f, kFieldAt + 5.f);
		ASSERT_TRUE(ground) << "not taken when told of by the next frame";
		EXPECT_NEAR(*ground, expected, kFieldHeightNear);
	}

	// Land laid anew (Ground::relay) is what bodies stand on from the next frame: a pit several metres under the field's own
	// lowest, what rested there falling into it. Finer ground laid over it goes with what it lay on -- the land whole again
	// there, no hole where that was cut in --, that beside it stays; and it can be laid again.
	TEST(Physics, LandLaidAnewIsWhatBodiesStandOn) {
		auto& registry = ECSHandler::registry();
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_NE(physics, nullptr);
		constexpr float kLandAt = 5000.f;
		constexpr int kN = 65;
		constexpr float kStepMetres = 1.f;
		const auto entity = registry.takeEntity();
		JPH::BodyID ball;
		const Finally takeOut([&] {
			if (!ball.IsInvalid()) {
				physics->world().GetBodyInterface().RemoveBody(ball);
				physics->world().GetBodyInterface().DestroyBody(ball);
			}
			physics->replaceStatic(entity, {});
			step();
			ECSHandler::destroyEntity(entity);
			step();
		});
		registry.addComponent<TransformComponent>(entity, entity);
		registry.pinComponent<TransformComponent>(entity)->setPos({ kLandAt, 2.f, kLandAt });
		registry.addComponent<ComponentsModule::HeightfieldComponent>(entity,
			ComponentsModule::HeightfieldComponent{ kN, kStepMetres * (kN - 1), std::make_shared<const std::vector<float>>(kN * kN, 0.f), 0x9200 });
		step(3);
		PropertiesModule::emitSceneLoaded({ "", entity, { entity } });
		step();
		const float corner = kLandAt - 0.5f * kStepMetres * (kN - 1);
		const auto under = [&](const float x, const float z) { return groundUnder(*physics, corner + x, corner + z).value_or(-1000.f); };
		ASSERT_NEAR(under(20.5f, 20.5f), 2.f, kFieldHeightNear);

		// Two finer squares side by side, pressed 10 cm, over cells 16 to 24 and 24 to 32 along x, 16 to 24 along z.
		const SystemsModule::TerrainCollider::Grid grid{ kN, kStepMetres, { corner, 2.f, corner } };
		const auto pressed = [&](const int x) {
			const int count = SystemsModule::TerrainCollider::samples(8, 4);
			physics->setFineGround(x, 16, 8, SystemsModule::TerrainCollider::fine(grid, x, 16, 8, 4, std::vector<float>(static_cast<size_t>(count) * count, 1.9f), 0.2f), {});
		};
		pressed(16);
		pressed(24);
		JPH::BodyCreationSettings settings(new JPH::BoxShape(JPH::Vec3::sReplicate(0.2f)), JPH::RVec3(corner + 18.5f, 2.15f, corner + 20.5f), JPH::Quat::sIdentity(),
			JPH::EMotionType::Dynamic, SystemsModule::PhysicsSystem::kMoving);
		ball = physics->world().GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::Activate);
		ASSERT_FALSE(ball.IsInvalid());
		step(120);
		ASSERT_NEAR(under(20.5f, 20.5f), 1.9f, kFieldHeightNear);
		ASSERT_NEAR(under(28.5f, 20.5f), 1.9f, kFieldHeightNear);
		const auto ballAt = [&] { return static_cast<float>(physics->world().GetBodyInterface().GetPosition(ball).GetY()); };
		ASSERT_NEAR(ballAt(), 2.1f, 0.03f);

		// A pit five metres deep, its flat bottom over samples 16 to 20 square, its rim at 14 and 22: under the first square alone.
		const auto lay = [&](const float down) {
			std::vector<float> heights;
			for (int j = 14; j <= 22; ++j) {
				for (int i = 14; i <= 22; ++i) {
					const int out = (std::max)(std::abs(i - 18), std::abs(j - 18));
					heights.push_back(out <= 2 ? -down : out == 3 ? -down * 0.5f : 0.f);
				}
			}
			ASSERT_TRUE(Ground::relay(entity, 14, 14, 9, 9, heights));
			step();
		};
		lay(5.f);
		EXPECT_NEAR(under(18.5f, 18.5f), -3.f, 2.f * kFieldHeightNear);
		EXPECT_NEAR(under(20.5f, 20.5f), -3.f + 1.25f + 1.25f, 0.6f) << "a hole, or the finer ground, where the pit's side is";
		EXPECT_NEAR(under(16.5f, 23.5f), 2.f, kFieldHeightNear) << "the finer ground over the pit is still there past its rim";
		EXPECT_NEAR(under(28.5f, 20.5f), 1.9f, kFieldHeightNear) << "the finer ground beside it is gone";
		EXPECT_NEAR(under(24.5f, 20.5f), 1.9f, kFieldHeightNear) << "the land gives back over the finer ground beside it";
		step(150);
		EXPECT_NEAR(ballAt(), -2.8f, 0.05f) << "what rested there does not lie at the pit's bottom";
		// Finer ground laid on it again, on the land there now, and the land filled in again.
		pressed(16);
		step();
		EXPECT_NEAR(under(18.5f, 18.5f), 1.9f, kFieldHeightNear);
		// What goes through the ground by its group goes through the finer as through the land's own.
		{
			class NotTheGround final : public JPH::GroupFilter {
			public:
				bool CanCollide(const JPH::CollisionGroup&, const JPH::CollisionGroup& other) const override {
					return other.GetGroupID() != SystemsModule::TerrainCollider::kGroup;
				}
			};
			auto& bodies = physics->world().GetBodyInterface();
			for (const float x : { 18.5f, 40.5f }) {
				settings.mPosition = JPH::RVec3(corner + x, 2.3f, corner + 20.5f);
				settings.mCollisionGroup = JPH::CollisionGroup(new NotTheGround, 0, 0);
				const auto through = bodies.CreateAndAddBody(settings, JPH::EActivation::Activate);
				ASSERT_FALSE(through.IsInvalid());
				step(60);
				EXPECT_LT(static_cast<float>(bodies.GetPosition(through).GetY()), 0.f) << "held up by the ground at " << x;
				bodies.RemoveBody(through);
				bodies.DestroyBody(through);
			}
		}
		lay(0.f);
		EXPECT_NEAR(under(18.5f, 18.5f), 2.f, 2.f * kFieldHeightNear);
	}

	// An application's upright capsules go by the scenes' rule too: what a source reports is in the world at once while
	// it has not stepped, and asked for again when a scene is loaded after -- at once before the world steps, between two
	// steps once it does -- the capsules then standing where the source now says, none where it said before.
	TEST(Physics, StaticCapsulesTakeWhatStandsAndListen) {
		Math::Vec3 at{ 5000.f, 0.f, 5000.f };
		const auto standsAt = [](const SystemsModule::PhysicsSystem& world, const Math::Vec3& place) {
			return groundUnder(world, place.x, place.z).has_value();
		};
		SystemsModule::PhysicsSystem made;
		ASSERT_FALSE(standsAt(made, at)) << "something stands where the capsule goes";
		made.addStaticCapsules([&at](std::vector<SystemsModule::PhysicsSystem::StaticCapsule>& out) { out.push_back({ at, 0.5f, 3.f }); });
		EXPECT_TRUE(standsAt(made, at)) << "not in at once in a world that has not stepped";

		const auto first = at;
		at = { 5010.f, 0.f, 5000.f };
		PropertiesModule::emitSceneLoaded({ "", ecss::INVALID_ID, {} });
		EXPECT_TRUE(standsAt(made, at)) << "not asked for again when a scene was loaded";
		EXPECT_FALSE(standsAt(made, first)) << "the capsule before still stands";

		made.update(kFrameTime);
		const auto second = at;
		at = { 5020.f, 0.f, 5000.f };
		PropertiesModule::emitSceneLoaded({ "", ecss::INVALID_ID, {} });
		EXPECT_TRUE(standsAt(made, second)) << "changed in a world that steps, not between two of its steps";
		EXPECT_FALSE(standsAt(made, at));
		made.update(kFrameTime);
		EXPECT_TRUE(standsAt(made, at)) << "not in by the next step";
		EXPECT_FALSE(standsAt(made, second)) << "the capsule before still stands";
	}

	// What the application calls a capsule is its shape's own user data, read through the compound it is batched into by
	// the sub-shape met: what meets it (a contact, a ray, a shape filter) can tell which it is.
	TEST(Physics, AStaticCapsuleCarriesWhatTheApplicationCallsIt) {
		const Math::Vec3 at{ 6000.f, 0.f, 6000.f };
		const Math::Vec3 beside{ 6002.f, 0.f, 6000.f };
		SystemsModule::PhysicsSystem made;
		made.addStaticCapsules([&](std::vector<SystemsModule::PhysicsSystem::StaticCapsule>& out) {
			out.push_back({ at, 0.3f, 3.f, 41u });
			out.push_back({ beside, 0.3f, 3.f });
		});
		const auto calledAt = [&](const Math::Vec3& place) -> int64_t {
			const JPH::RRayCast ray{ JPH::RVec3(place.x, 10.0, place.z), JPH::Vec3(0.f, -20.f, 0.f) };
			JPH::RayCastResult hit;
			if (!made.world().GetNarrowPhaseQuery().CastRay(ray, hit)) {
				return -1;
			}
			const JPH::BodyLockRead lock(made.world().GetBodyLockInterface(), hit.mBodyID);
			if (!lock.Succeeded() || lock.GetBody().GetShape()->GetSubType() != JPH::EShapeSubType::StaticCompound) {
				return -2;
			}
			return static_cast<int64_t>(lock.GetBody().GetShape()->GetSubShapeUserData(hit.mSubShapeID2));
		};
		EXPECT_EQ(calledAt(at), 41);
		EXPECT_EQ(calledAt(beside), 0);
	}

	// A scene told of after a world is made is laid in as a world made once the scene is there lays it, body for body,
	// whatever order its entities are told in: the models' bodies by id -- a child's where its parent puts it -- then the
	// heightfields no model draws, by id. Told here with the field among the models and the child before the second
	// model; then a world is made and takes the same from the registry.
	TEST(Physics, ASceneToldLaterLaysWhatOneThereLays) {
		auto& registry = ECSHandler::registry();
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_NE(physics, nullptr);
		constexpr const char* kCube = "models/cube.fbx";
		ASSERT_NE(AssetsModule::ModelLoader::instance()->load(kCube), nullptr) << kCube << " did not load";
		step();

		// Made before the scene, so it is told of it; no SystemManager steps it, so it lays the scene in at once.
		SystemsModule::PhysicsSystem told;
		ASSERT_TRUE(laidAtTheOrderTest(told).empty()) << "something stands where the test's colliders go";

		// Taken out however the test ends: the bodies the engine's world was told of, then the entities.
		std::vector<ecss::EntityId> made;
		const Finally takeOut([&] {
			for (const auto entity : made) {
				physics->replaceStatic(entity, {});
			}
			step();
			ECSHandler::destroyEntities(made);
			step();
		});
		const auto cube = [&](const Math::Vec3& pos, const Math::Vec3& rotate) {
			const auto entity = PropertiesModule::PropertiesSystem::spawnModel(kCube, pos, Math::Vec3{ 1.f }, rotate);
			if (auto model = registry.pinComponent<ModelComponent>(entity)) {
				model->collider = true;
				made.push_back(entity);
				return entity;
			}
			return ecss::INVALID_ID;
		};
		const auto first = cube({ kOrderAt, 0.f, kOrderAt }, { 0.f, 30.f, 0.f });
		const auto second = cube({ kOrderAt + 12.f, 0.f, kOrderAt - 6.f }, {});
		const auto child = cube({ 0.f, 0.f, 6.f }, { 0.f, 0.f, 15.f });
		ASSERT_NE(first, ecss::INVALID_ID) << kCube << " not spawned";
		ASSERT_NE(second, ecss::INVALID_ID) << kCube << " not spawned";
		ASSERT_NE(child, ecss::INVALID_ID) << kCube << " not spawned";
		const auto field = registry.takeEntity();
		made.push_back(field);
		registry.addComponent<TransformComponent>(field, field);
		if (auto transform = registry.pinComponent<TransformComponent>(field)) {
			transform->setPos({ kOrderAt, -3.f, kOrderAt + 20.f });
		}
		registry.addComponent<ComponentsModule::HeightfieldComponent>(field, ComponentsModule::HeightfieldComponent{ kFieldSamples, kFieldSize, fieldHeights(), 1 });
		// The child hung under the first once that stands still, so it is worked out from where the first stands, and the
		// render copies of all four written.
		step();
		Hierarchy::setParent(child, first);
		if (auto transform = registry.pinComponent<TransformComponent>(child)) {
			transform->markDirty();
		}
		step(3);

		PropertiesModule::emitSceneLoaded({ "", first, { first, field, child, second } });
		SystemsModule::PhysicsSystem there;

		const auto toldLaid = laidAtTheOrderTest(told);
		const auto thereLaid = laidAtTheOrderTest(there);
		ASSERT_GE(thereLaid.size(), 4u) << "not laid in by a world made once the scene is there";
		EXPECT_TRUE(thereLaid.back().field) << "the heightfield not after the models";
		ASSERT_EQ(toldLaid.size(), thereLaid.size()) << "not all laid in when told of";
		for (size_t i = 0; i < thereLaid.size(); ++i) {
			EXPECT_EQ(toldLaid[i].type, thereLaid[i].type) << "body " << i << ": laid in another order";
			EXPECT_EQ(toldLaid[i].field, thereLaid[i].field) << "body " << i << ": laid in another order";
			EXPECT_TRUE(toldLaid[i].bounds == thereLaid[i].bounds) << "body " << i << ": laid in another order";
		}
		// And they stand alike: a grid of rays down over the place meets the same heights in both.
		int hits = 0;
		for (int i = 0; i < 5; ++i) {
			for (int j = 0; j < 5; ++j) {
				const float x = kOrderAt - 10.f + 7.5f * static_cast<float>(i);
				const float z = kOrderAt - 10.f + 7.5f * static_cast<float>(j);
				const auto inThere = groundUnder(there, x, z);
				EXPECT_EQ(groundUnder(told, x, z), inThere) << "at " << x << ", " << z;
				hits += inThere ? 1 : 0;
			}
		}
		EXPECT_GT(hits, 0) << "no ray met anything: the heights above prove nothing";
	}

	// A world full to its last body leaves a static collider out and keeps no body it did not make: told of the collider
	// again while it is full, and again once there is room, it is in the world then. A body never made, its id kept, was
	// taken for one the next time, its shape asked for and read through nothing.
	TEST(Physics, AFullWorldLeavesAStaticColliderOutAndTakesItWhenThereIsRoom) {
		SystemsModule::PhysicsSystem made;
		auto& bodies = made.world().GetBodyInterface();
		const JPH::ShapeRefC small = new JPH::BoxShape(JPH::Vec3::sReplicate(0.1f));
		std::vector<JPH::BodyID> filler;
		for (;;) {
			JPH::BodyCreationSettings settings(small, JPH::RVec3(-9000.f, 0.f, -9000.f), JPH::Quat::sIdentity(), JPH::EMotionType::Static,
				SystemsModule::PhysicsSystem::kStatic);
			auto* body = bodies.CreateBody(settings);
			if (!body) {
				break;
			}
			filler.push_back(body->GetID());
		}
		ASSERT_FALSE(filler.empty());
		constexpr float kBoxAt = 7000.f;
		const auto box = [&] {
			return std::vector<JPH::ShapeRefC>{ new JPH::BoxShape(JPH::Vec3(2.f, 2.f, 2.f)) };
		};
		const auto there = [&] { return made.castRay({ kBoxAt, 500.f, kBoxAt }, { 0.f, -1000.f, 0.f }).has_value(); };
		// Shapes stand where they are: the box moved there by a compound of one.
		const auto placed = [&] {
			JPH::StaticCompoundShapeSettings compound;
			compound.AddShape(JPH::Vec3(kBoxAt, 0.f, kBoxAt), JPH::Quat::sIdentity(), box().front());
			return std::vector<JPH::ShapeRefC>{ compound.Create().Get() };
		};
		const ecss::EntityId entity = 900001;
		made.replaceStatic(entity, placed());
		made.update(kFrameTime);
		EXPECT_FALSE(there()) << "in a full world";
		made.replaceStatic(entity, placed());
		made.update(kFrameTime);
		EXPECT_FALSE(there());
		bodies.DestroyBody(filler.back());
		filler.pop_back();
		made.replaceStatic(entity, placed());
		made.update(kFrameTime);
		EXPECT_TRUE(there()) << "not in once there was room";
		bodies.DestroyBodies(filler.data(), static_cast<int>(filler.size()));
	}

	// A step callback added Last is called after all the others, whatever order they were added in, and after what the
	// step wakes (wakeReached), right before the world steps: it meets the bodies as the step begins with them -- one
	// another callback put elsewhere outright where it was put, one another took out of the world gone, a thin bar asleep
	// that a heavy box going 6.4 m/s 5 cm off (11 cm a step) is about to strike awake.
	TEST(Physics, ALastStepCallbackMeetsTheBodiesAsTheStepBeginsWithThem) {
		SystemsModule::PhysicsSystem made;
		auto& bodies = made.world().GetBodyInterface();
		const JPH::RVec3 at(8000.f, 50.f, 8000.f);
		const auto add = [&](const JPH::Vec3 half, const JPH::RVec3 where, const JPH::Vec3 going, const bool awake) {
			JPH::BodyCreationSettings settings(new JPH::BoxShape(half), where, JPH::Quat::sIdentity(), JPH::EMotionType::Dynamic,
				SystemsModule::PhysicsSystem::kMoving);
			settings.mLinearVelocity = going;
			return bodies.CreateAndAddBody(settings, awake ? JPH::EActivation::Activate : JPH::EActivation::DontActivate);
		};
		const auto bar = add(JPH::Vec3(1.f, 0.025f, 0.025f), at, JPH::Vec3::sZero(), false);
		add(JPH::Vec3(0.9f, 0.7f, 2.f), at + JPH::Vec3(0.f, 0.f, 0.025f + 0.05f + 2.f), JPH::Vec3(0.f, 0.f, -6.4f), true);
		const auto put = add(JPH::Vec3::sReplicate(0.3f), at + JPH::Vec3(20.f, 0.f, 0.f), JPH::Vec3::sZero(), true);
		const auto gone = add(JPH::Vec3::sReplicate(0.3f), at + JPH::Vec3(40.f, 0.f, 0.f), JPH::Vec3::sZero(), true);
		const JPH::RVec3 there = at + JPH::Vec3(60.f, 0.f, 0.f);
		std::vector<int> called;
		bool barAwake = false, goneThere = true;
		JPH::RVec3 putAt = JPH::RVec3::sZero();
		made.addStepCallback([&](float) {
			called.push_back(1);
			EXPECT_FALSE(bodies.IsActive(bar)) << "woken before the callbacks";
		});
		made.addStepCallback(
			[&](float) {
				called.push_back(3);
				barAwake = bodies.IsActive(bar);
				putAt = bodies.GetPosition(put);
				goneThere = bodies.IsAdded(gone);
			},
			SystemsModule::PhysicsSystem::StepTurn::Last);
		made.addStepCallback([&](float) {
			called.push_back(2);
			bodies.SetPosition(put, there, JPH::EActivation::Activate);
			bodies.RemoveBody(gone);
			bodies.DestroyBody(gone);
		});
		made.update(kFrameTime);
		EXPECT_EQ(called, (std::vector<int>{ 1, 2, 3 }));
		EXPECT_TRUE(barAwake) << "met before the step woke it";
		EXPECT_LT(static_cast<float>((putAt - there).Length()), 1e-4f) << "met where it was before it was put";
		EXPECT_FALSE(goneThere);
	}

	// The world falls by its gravity field, the Earth's while it has none, and again once the field is gone.
	TEST(Physics, TheWorldFallsByItsGravityField) {
		auto* physics = ECSHandler::getSystem<SystemsModule::PhysicsSystem>();
		ASSERT_NE(physics, nullptr);
		const auto gravity = [&] {
			const auto g = physics->world().GetGravity();
			return Math::Vec3{ g.GetX(), g.GetY(), g.GetZ() };
		};
		step();
		EXPECT_EQ(gravity(), (Math::Vec3{ 0.f, -9.81f, 0.f })) << "with no field, not the Earth's";

		auto& registry = ECSHandler::registry();
		const auto id = registry.takeEntity();
		registry.addComponent<TransformComponent>(id, id);
		*registry.addComponent<ComponentsModule::FieldComponent>(id) = { .role = ComponentsModule::FieldComponent::Role::Gravity,
			.direction = { 0.f, -1.f, 0.f }, .strength = 1.62f };
		step();
		const auto moon = gravity();
		EXPECT_NEAR(moon.y, -1.62f, 1e-5f) << "not the field's";
		EXPECT_NEAR(moon.x, 0.f, 1e-6f);

		ECSHandler::destroyEntity(id);
		step();
		EXPECT_EQ(gravity(), (Math::Vec3{ 0.f, -9.81f, 0.f })) << "the field gone, not the Earth's again";
	}
}
