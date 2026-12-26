#include <chrono>
#include <iterator>
#include <thread>
#include <utility>
#include <vector>

#include <Jolt/Jolt.h>
#include <Jolt/Physics/Body/BodyCreationSettings.h>
#include <Jolt/Physics/Collision/Shape/BoxShape.h>
#include <Jolt/Physics/Collision/Shape/RotatedTranslatedShape.h>

#include "EngineTestFixture.h"
#include "systemsModule/systems/PhysicsSystem.h"

namespace SFE::EngineTests {
	namespace {
		using SystemsModule::PhysicsSystem;

		constexpr JPH::ObjectLayer kLayers[] = { PhysicsSystem::kStatic, PhysicsSystem::kMoving, PhysicsSystem::kHeld, PhysicsSystem::kCharacter,
			PhysicsSystem::kFirm, PhysicsSystem::kWalked };
		// Which of kLayers meet which, in that order down and across.
		constexpr bool kMeet[6][6] = {
			{ false, true, false, true, true, false },    // static: only what moves
			{ true, true, false, true, true, false },     // moving
			{ false, false, false, false, false, false }, // held: nothing
			{ true, true, false, true, true, false },     // a character's capsule
			{ true, true, false, true, true, false },     // firm: as what moves
			{ false, false, false, false, false, false }, // for the walks alone: nothing
		};
		// The broad phase's two layers, as the physics numbers them.
		constexpr JPH::BroadPhaseLayer kStaticPhase{ 0 };
		constexpr JPH::BroadPhaseLayer kMovingPhase{ 1 };

		// The engine's world.
		PhysicsSystem* world() { return ECSHandler::getSystem<PhysicsSystem>(); }

		// Where a box 0.2 m across stands, on a layer, moving or not, for a test: taken out after it.
		struct Box {
			PhysicsSystem& physics;
			JPH::BodyID body;
			Box(PhysicsSystem& in, const JPH::RVec3& at, JPH::EMotionType motion, JPH::ObjectLayer layer) : physics(in) {
				JPH::BodyCreationSettings settings(new JPH::BoxShape(JPH::Vec3::sReplicate(0.1f)), at, JPH::Quat::sIdentity(), motion, layer);
				settings.mGravityFactor = 0.f;
				settings.mIsSensor = false;
				body = physics.world().GetBodyInterface().CreateAndAddBody(settings, JPH::EActivation::DontActivate);
			}
			~Box() {
				physics.world().GetBodyInterface().RemoveBody(body);
				physics.world().GetBodyInterface().DestroyBody(body);
			}
		};
	}

	// What never moves meets only what does, what is carried meets nothing, and all else meets all else.
	TEST(PhysicsLayers, WhichLayersMeet) {
		auto* physics = world();
		ASSERT_NE(physics, nullptr);
		const auto& pairs = physics->layerPairFilter();
		for (size_t a = 0; a < std::size(kLayers); ++a) {
			for (size_t b = 0; b < std::size(kLayers); ++b) {
				EXPECT_EQ(pairs.ShouldCollide(kLayers[a], kLayers[b]), kMeet[a][b]) << "layers " << kLayers[a] << " and " << kLayers[b];
			}
		}
	}

	// Two broad-phase layers, what never moves in one and all else in the other. What never moves is looked for only
	// among what moves, and what is carried nowhere.
	TEST(PhysicsLayers, TheBroadPhase) {
		auto* physics = world();
		ASSERT_NE(physics, nullptr);
		const auto& layers = physics->world().GetBroadPhaseLayerInterface();
		EXPECT_EQ(layers.GetNumBroadPhaseLayers(), 2u);
		EXPECT_TRUE(layers.GetBroadPhaseLayer(PhysicsSystem::kStatic) == kStaticPhase);
		for (const auto layer : { PhysicsSystem::kMoving, PhysicsSystem::kHeld, PhysicsSystem::kCharacter, PhysicsSystem::kFirm, PhysicsSystem::kWalked }) {
			EXPECT_TRUE(layers.GetBroadPhaseLayer(layer) == kMovingPhase) << "layer " << layer;
		}
		const auto& against = physics->broadPhaseFilter();
		EXPECT_FALSE(against.ShouldCollide(PhysicsSystem::kStatic, kStaticPhase));
		EXPECT_TRUE(against.ShouldCollide(PhysicsSystem::kStatic, kMovingPhase));
		for (const auto layer : { PhysicsSystem::kHeld, PhysicsSystem::kWalked }) {
			EXPECT_FALSE(against.ShouldCollide(layer, kStaticPhase)) << "layer " << layer;
			EXPECT_FALSE(against.ShouldCollide(layer, kMovingPhase)) << "layer " << layer;
		}
		for (const auto layer : { PhysicsSystem::kMoving, PhysicsSystem::kCharacter, PhysicsSystem::kFirm }) {
			EXPECT_TRUE(against.ShouldCollide(layer, kStaticPhase)) << "layer " << layer;
			EXPECT_TRUE(against.ShouldCollide(layer, kMovingPhase)) << "layer " << layer;
		}
	}

	// The world stands its bodies by the rules of PhysicsLayers.h, the ones a world made elsewhere (a test's) can be
	// given too: its layer pairs, its broad phase and what it looks for in it are those types.
	TEST(PhysicsLayers, TheWorldKeepsTheseRules) {
		auto* physics = world();
		ASSERT_NE(physics, nullptr);
		EXPECT_NE(dynamic_cast<const SystemsModule::PhysicsLayers::ObjectPairs*>(&physics->layerPairFilter()), nullptr);
		EXPECT_NE(dynamic_cast<const SystemsModule::PhysicsLayers::ObjectVsBroadPhase*>(&physics->broadPhaseFilter()), nullptr);
		EXPECT_NE(dynamic_cast<const SystemsModule::PhysicsLayers::BroadPhase*>(&physics->world().GetBroadPhaseLayerInterface()), nullptr);
		EXPECT_EQ(PhysicsSystem::kStatic, SystemsModule::PhysicsLayers::kStatic);
		EXPECT_EQ(PhysicsSystem::kMoving, SystemsModule::PhysicsLayers::kMoving);
		EXPECT_EQ(PhysicsSystem::kHeld, SystemsModule::PhysicsLayers::kHeld);
		EXPECT_EQ(PhysicsSystem::kCharacter, SystemsModule::PhysicsLayers::kCharacter);
		EXPECT_TRUE(SystemsModule::PhysicsLayers::kStaticPhase == kStaticPhase);
		EXPECT_TRUE(SystemsModule::PhysicsLayers::kMovingPhase == kMovingPhase);
	}

	// A query through the world (a ray, a shape cast) by StaticOrMoving touches what stands and what moves, and looks through
	// what a hand holds and a character's own capsule.
	TEST(PhysicsLayers, AQueryTouchesWhatStandsAndWhatMoves) {
		const SystemsModule::PhysicsLayers::StaticOrMoving touched;
		EXPECT_TRUE(touched.ShouldCollide(PhysicsSystem::kStatic));
		EXPECT_TRUE(touched.ShouldCollide(PhysicsSystem::kMoving));
		EXPECT_FALSE(touched.ShouldCollide(PhysicsSystem::kHeld));
		EXPECT_FALSE(touched.ShouldCollide(PhysicsSystem::kCharacter));
		EXPECT_TRUE(touched.ShouldCollide(PhysicsSystem::kFirm));
		EXPECT_FALSE(touched.ShouldCollide(PhysicsSystem::kWalked));
	}

	// A walk is stopped by what stands -- a loose body made static, a heap's, too --, by what is firm though it moves, and by
	// what is there for the walks alone; it goes through what lies loose, what is held and another's own capsule. Any other
	// ray finds all of them but what is there for the walks alone.
	TEST(PhysicsLayers, WhatStopsAWalk) {
		auto* physics = world();
		ASSERT_NE(physics, nullptr);
		struct Case {
			const char* what;
			JPH::EMotionType motion;
			JPH::ObjectLayer layer;
			bool walk;
			bool ray;
		};
		const Case cases[] = {
			{ "standing", JPH::EMotionType::Static, PhysicsSystem::kStatic, true, true },
			{ "loose", JPH::EMotionType::Dynamic, PhysicsSystem::kMoving, false, true },
			{ "frozen in a heap", JPH::EMotionType::Static, PhysicsSystem::kMoving, true, true },
			{ "held", JPH::EMotionType::Dynamic, PhysicsSystem::kHeld, false, true },
			{ "a character's capsule", JPH::EMotionType::Kinematic, PhysicsSystem::kCharacter, false, true },
			{ "a door", JPH::EMotionType::Dynamic, PhysicsSystem::kFirm, true, true },
			{ "for the walks alone", JPH::EMotionType::Kinematic, PhysicsSystem::kWalked, true, false },
		};
		for (const auto& one : cases) {
			const Box box(*physics, JPH::RVec3(4000.f, 500.f, 4000.f), one.motion, one.layer);
			auto quiet = physics->quiet();
			while (!quiet.owns_lock()) {
				std::this_thread::yield();
				quiet = physics->quiet();
			}
			EXPECT_EQ(physics->castWalk({ 3999.f, 500.f, 4000.f }, { 2.f, 0.f, 0.f }).has_value(), one.walk) << one.what;
			EXPECT_EQ(physics->castRay({ 3999.f, 500.f, 4000.f }, { 2.f, 0.f, 0.f }).has_value(), one.ray) << one.what;
		}
	}

	// A step's callbacks go by their turns, whatever order they are added in: the first ones, then the others as added,
	// then the last. While they go nobody finds the world quiet; between steps anyone does.
	TEST(PhysicsLayers, AStepsTurnsAndTheQuietBetween) {
		PhysicsSystem physics;
		std::vector<int> order;
		bool quietInside = true;
		physics.addStepCallback([&](float) { order.push_back(4); }, PhysicsSystem::StepTurn::Last);
		physics.addStepCallback([&](float) { order.push_back(2); });
		physics.addStepCallback([&](float) {
			order.push_back(1);
			// Asked from another thread, as it is meant to be.
			std::thread([&] { quietInside = physics.quiet().owns_lock(); }).join();
		}, PhysicsSystem::StepTurn::First);
		physics.addStepCallback([&](float) { order.push_back(3); });
		for (int k = 0; k < 100 && order.empty(); ++k) {
			physics.update(1.f / 60.f);
			std::this_thread::sleep_for(std::chrono::milliseconds(5));
		}
		ASSERT_GE(order.size(), 4u);
		EXPECT_EQ(std::vector<int>(order.begin(), order.begin() + 4), (std::vector<int>{ 1, 2, 3, 4 }));
		EXPECT_FALSE(quietInside);
		EXPECT_TRUE(physics.quiet().owns_lock());
	}

	// Held, the world makes no step however often it is updated: nothing falls, no step's callback goes, and what is laid in
	// between steps is laid in meanwhile. Let go by the last that holds it, it steps on from there, the time gone by not
	// made up for.
	TEST(PhysicsLayers, HeldItMakesNoStepAndTakesInWhatIsLaid) {
		PhysicsSystem physics;
		int steps = 0;
		int told = 0; // steps told that what stands moved there
		const JPH::RVec3 at(8000.f, 100.f, 8000.f);
		const auto over = [&] {
			const auto& moved = physics.standsMoved();
			return std::any_of(moved.begin(), moved.end(), [&](const JPH::AABox& box) { return box.Overlaps(JPH::AABox(JPH::Vec3(at), 1.f)); });
		};
		physics.addStepCallback([&](float) {
			++steps;
			told += over() ? 1 : 0;
		});
		auto& bodies = physics.world().GetBodyInterface();
		const auto box = bodies.CreateAndAddBody(JPH::BodyCreationSettings(new JPH::BoxShape(JPH::Vec3::sReplicate(0.2f)), at, JPH::Quat::sIdentity(),
			JPH::EMotionType::Dynamic, PhysicsSystem::kMoving), JPH::EActivation::Activate);
		PhysicsSystem::Hold first(physics);
		{
			const PhysicsSystem::Hold second(physics);
			physics.update(1.f / 60.f);
		}
		physics.replaceStatic(900002, { new JPH::RotatedTranslatedShape(JPH::Vec3(8000.f, 99.f, 8000.f), JPH::Quat::sIdentity(), new JPH::BoxShape(JPH::Vec3(2.f, 0.5f, 2.f))) });
		for (int k = 0; k < 60; ++k) {
			physics.update(1.f / 60.f);
		}
		EXPECT_EQ(steps, 0);
		EXPECT_EQ(bodies.GetPosition(box), at);
		EXPECT_TRUE(over()) << "what was laid between the steps is not told to the next one";
		EXPECT_TRUE(physics.castRay({ 8001.5f, 101.f, 8000.f }, { 0.f, -2.f, 0.f }).has_value()) << "what was laid is not in";
		auto moved = std::move(first);
		EXPECT_FALSE(static_cast<bool>(first));
		moved.release();
		physics.update(1.5f / 60.f);
		EXPECT_EQ(steps, 1);
		for (int k = 0; k < 60; ++k) {
			physics.update(1.f / 60.f);
		}
		EXPECT_NEAR(static_cast<float>(bodies.GetPosition(box).GetY()), 99.7f, 0.02f) << "not come to rest on what was laid";
		EXPECT_EQ(told, 1) << "told once, to the step after";
	}
}
