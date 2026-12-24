// The material table the scene shares with what draws by itself (a pass with materials of its own): the scene built again
// whole (GpuScene::rebuildAll) gives back its own holds and no others.
#include <cstring>

#include "EngineTestFixture.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/TransformComponent.h"
#include "ecss/Registry.h"
#include "renderModule/GpuMaterial.h"
#include "renderModule/GpuMaterialTable.h"
#include "renderModule/GpuScene.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::EngineTests {
	namespace {
		ecss::EntityId spawnDrawn(const uint32_t mesh, const ComponentsModule::MaterialComponent& material) {
			auto& registry = ECSHandler::registry();
			const auto id = registry.takeEntity();
			registry.addComponent<ComponentsModule::TransformComponent>(id, id);
			registry.addComponent<ComponentsModule::MeshComponent>(id)->meshGraph.root().value = { mesh, 0, 0, 3, 3 };
			*registry.addComponent<ComponentsModule::MaterialComponent>(id) = material;
			SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
			return id;
		}

		bool sameEntry(const Render::SfeMaterial& a, const Render::SfeMaterial& b) {
			return std::memcmp(&a, &b, sizeof(Render::SfeMaterial)) == 0;
		}
	}

	// A material held beside the scene keeps its index and its entry through the scene built again, and a material taken
	// after is not given that index (a beard drew with an animal's fur once the scene had wiped the table under it); the
	// scene draws on with the materials it had, each held as many times as before, none leaked or let go of twice.
	TEST(EngineTest, ASceneBuiltAgainKeepsWhatOthersHold) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		auto& materials = renderSystem->materials();
		auto& scene = renderSystem->scene();
		// What the tests before left in the scene and nothing draws (a shape with no copies) goes as it is built again.
		scene.markDirty();
		step(2);
		const size_t liveBefore = materials.liveEntries();

		constexpr uint32_t kMesh = (1u << 21) + 41;
		ComponentsModule::MaterialComponent drawn;
		drawn.user[0] = Math::Vec4{ 0.125f, 0.25f, 0.375f, 0.5f };
		const auto entity = spawnDrawn(kMesh, drawn);
		ComponentsModule::MaterialComponent own;
		own.tint = Math::Vec3{ 0.36f, 0.24f, 0.15f };
		const auto held = materials.acquire(own);
		const auto entryHeld = materials.entry(held);
		bool gone = false;
		const Finally takeOut([entity, held, &materials, &gone] {
			materials.release(held);
			if (!gone) {
				ECSHandler::destroyEntity(entity);
			}
			step(2);
		});
		for (int frame = 0; frame < 300 && scene.batchesOfMesh(Render::GpuScene::List::GBuffer, kMesh) == 0; ++frame) {
			step();
		}
		ASSERT_EQ(scene.batchesOfMesh(Render::GpuScene::List::GBuffer, kMesh), 1u) << "the entity never reached the scene";
		const size_t liveDrawn = materials.liveEntries();

		scene.markDirty();
		step(2);
		ASSERT_EQ(scene.batchesOfMesh(Render::GpuScene::List::GBuffer, kMesh), 1u) << "the scene built again lost the entity";
		EXPECT_EQ(materials.liveEntries(), liveDrawn) << "the scene built again holds other materials than it had";

		// Taken again, the material held beside the scene is the entry it was: still known by what it is.
		const auto again = materials.acquire(own);
		EXPECT_EQ(again, held) << "the material held beside the scene was dropped from the table";
		materials.release(again);
		ComponentsModule::MaterialComponent next;
		next.tint = Math::Vec3{ 0.5f, 0.5f, 0.5f };
		const auto taken = materials.acquire(next);
		EXPECT_NE(taken, held) << "a material taken after the scene was built again was given an index someone holds";
		EXPECT_TRUE(sameEntry(materials.entry(held), entryHeld)) << "the entry held beside the scene was changed";
		materials.release(taken);

		// The scene's own holds: as many as before. Its material still held while it draws it, and let go of once
		// the entity goes: given back exactly once.
		const auto drawnIndex = materials.acquire(drawn);
		EXPECT_EQ(materials.liveEntries(), liveDrawn) << "the scene no longer holds the material it draws";
		materials.release(drawnIndex);
		ECSHandler::destroyEntity(entity);
		gone = true;
		step(2);
		EXPECT_EQ(materials.liveEntries(), liveBefore + 1) << "the scene's holds of the entity's material were not given back once";
		EXPECT_TRUE(scene.validate());
	}
}
