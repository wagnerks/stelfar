#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "EngineTestFixture.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/Material.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "ecss/Registry.h"
#include "propertiesModule/ModelBinding.h"
#include "propertiesModule/PropertiesSystem.h"
#include "renderModule/GpuMaterial.h"
#include "renderModule/EntityUser.h"
#include "renderModule/GpuMaterialTable.h"
#include "renderModule/GpuScene.h"
#include "renderModule/MaterialRules.h"
#include "renderModule/MaterialTextures.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::EngineTests {
	using ComponentsModule::DrawClass;
	using ComponentsModule::TransformComponent;
	using Render::GpuScene;

	namespace {
		// An entity of the world drawn with `mesh` (an id past anything the world loads; nothing is drawn on this backend,
		// so a mesh only has to look uploaded) and `material`.
		ecss::EntityId spawn(const uint32_t mesh, const MaterialComponent& material, const bool skinned = false) {
			auto& registry = ECSHandler::registry();
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id);
			auto& drawn = registry.addComponent<MeshComponent>(id)->meshGraph.root().value;
			drawn = { mesh, 0, 0, 3, 3 };
			drawn.skinned = skinned;
			*registry.addComponent<MaterialComponent>(id) = material;
			SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
			return id;
		}

		// Frames until the G-buffer list holds `batches` batches of `mesh`, as many as the spawned entities take to
		// reach the scene through the transform and AABB workers.
		size_t stepUntil(const uint32_t mesh, const size_t batches) {
			const auto& scene = ECSHandler::getSystem<SystemsModule::RenderSystem>()->scene();
			for (int frame = 0; frame < 300 && scene.batchesOfMesh(GpuScene::List::GBuffer, mesh) < batches; ++frame) {
				step();
			}
			return scene.batchesOfMesh(GpuScene::List::GBuffer, mesh);
		}
	}

	// An entry is what the shaders read of the material it was acquired for: the application's lanes as they are and the
	// dissolve. A plain material has none of them. The ground marks nothing in it: which mesh the dense patch hides is the
	// patch's (TerrainPatch::host), not its material's.
	TEST(MaterialTable, EntryCarriesTheLanesAndTheDissolveNotTheGround) {
		Render::GpuMaterialTable table;
		MaterialComponent marked;
		marked.user = { Math::Vec4{ 1.f, 2.f, 3.f, 4.f }, Math::Vec4{ 5.f, 6.f, 7.f, -8.f } };
		marked.dissolve = 0.25f;
		marked.ground = true;
		const MaterialComponent plain;
		const auto markedIndex = table.acquire(marked);
		const auto plainIndex = table.acquire(plain);
		ASSERT_NE(markedIndex, plainIndex);

		const auto entry = table.entry(markedIndex);
		const float lanes[8] = { 1.f, 2.f, 3.f, 4.f, 5.f, 6.f, 7.f, -8.f };
		for (size_t i = 0; i < 8; ++i) {
			EXPECT_EQ(entry.user[i / 4][i % 4], lanes[i]) << "lane " << i;
		}
		EXPECT_EQ(entry.dissolve, 0.25f);

		const auto none = table.entry(plainIndex);
		for (size_t i = 0; i < 8; ++i) {
			EXPECT_EQ(none.user[i / 4][i % 4], 0.f) << "lane " << i;
		}
		EXPECT_EQ(none.dissolve, 0.f);
		EXPECT_EQ(entry.mapMask, none.mapMask);

		table.release(markedIndex);
		table.release(plainIndex);
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// Two materials share an entry exactly when the shaders could not tell them apart: a lane a 1024th apart, a lane
	// negative otherwise (a conversion that clamped below zero would join them), the ground, the dissolve each make
	// another; lanes closer than a 4096th, the table's step, share one.
	TEST(MaterialTable, LanesGroundAndDissolveTellMaterialsApart) {
		Render::GpuMaterialTable table;
		std::vector<uint32_t> held;
		const auto acquire = [&](const MaterialComponent& material) {
			held.push_back(table.acquire(material));
			return held.back();
		};
		MaterialComponent base;
		base.user[0] = Math::Vec4{ 0.25f, -1.f, 0.f, 0.f };
		const auto first = acquire(base);
		EXPECT_EQ(acquire(base), first) << "equal materials";
		EXPECT_EQ(table.liveEntries(), 1u);

		auto apart = base;
		apart.user[1].w = 1.f / 1024.f;
		EXPECT_NE(acquire(apart), first) << "a lane a 1024th apart";
		auto negative = base;
		negative.user[0].y = -2.f;
		EXPECT_NE(acquire(negative), first) << "a negative lane";
		auto ground = base;
		ground.ground = true;
		EXPECT_NE(acquire(ground), first) << "the ground";
		auto dissolved = base;
		dissolved.dissolve = 0.5f;
		EXPECT_NE(acquire(dissolved), first) << "the dissolve";
		EXPECT_EQ(table.liveEntries(), 5u);

		auto close = base;
		close.user[0].x = 0.25f + 1.f / 8192.f;
		EXPECT_EQ(acquire(close), first) << "lanes closer than a 4096th";

		for (const auto index : held) {
			table.release(index);
		}
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// The turn a material is drawn in: the ground as itself whatever else it says, else cut out exactly when its G-buffer
	// shader discards -- a cutoff, alpha from the maps, dithered, or the masked shader -- else solid. A masked asset whose
	// shader is swapped for one of the application's, cutoff 0, is solid, as its draw group always was.
	TEST(MaterialRules, DrawClassOfAMaterial) {
		using Render::MaterialRules::drawClass;
		const auto classOf = [](const auto change) {
			MaterialComponent material;
			change(material);
			return drawClass(material);
		};
		EXPECT_EQ(drawClass(MaterialComponent{}), DrawClass::Solid);
		EXPECT_EQ(classOf([](MaterialComponent& m) { m.alphaCutoff = 0.5f; }), DrawClass::Cutout);
		EXPECT_EQ(classOf([](MaterialComponent& m) { m.alphaDither = true; }), DrawClass::Cutout);
		EXPECT_EQ(classOf([](MaterialComponent& m) { m.alphaFromMaps = true; }), DrawClass::Cutout);
		EXPECT_EQ(classOf([](MaterialComponent& m) { m.fragmentShader = ComponentsModule::DefaultGBufferMaskedFS; }), DrawClass::Cutout);
		EXPECT_EQ(classOf([](MaterialComponent& m) {
			m.ground = true;
			m.alphaCutoff = 0.5f;
			m.alphaDither = true;
		}), DrawClass::Ground);

		SFE::Material asset;
		asset.alphaCutout = true;
		auto swapped = ComponentsModule::fromAssetMaterial(asset);
		ASSERT_EQ(swapped.fragmentShader, ComponentsModule::DefaultGBufferMaskedFS);
		EXPECT_EQ(drawClass(swapped), DrawClass::Cutout);
		swapped.fragmentShader = "shaders/own_surface.fs";
		EXPECT_EQ(drawClass(swapped), DrawClass::Solid);
	}

	// Every pass drawing materials lays out their set alike: a combined image sampler for each slot DIFFUSE..FUR in the
	// fragment stage, the relief's height map (HEIGHT, whatever picture fills it) in the tessellation's too, and the fur's
	// length in the vertex stage's (its shells raised by it). The writes for a material
	// without textures are exactly those bindings, each once: a write to a binding the layout lacks is a Vulkan error.
	TEST(MaterialTextures, LayoutHoldsEverySlotAndTheWritesNoMore) {
		const auto layout = Render::materialTextureLayout();
		std::set<uint32_t> slots;
		for (const auto& binding : layout.bindings) {
			EXPECT_EQ(binding.type, Render::DescriptorType::CombinedImageSampler) << "binding " << binding.binding;
			const bool heights = binding.binding == SFE::HEIGHT;
			const auto stages = heights ? Render::ShaderStage::Fragment | Render::ShaderStage::TessEval
				: binding.binding == SFE::FUR ? Render::ShaderStage::Fragment | Render::ShaderStage::Vertex : Render::ShaderStage::Fragment;
			EXPECT_EQ(binding.stageMask, stages) << "binding " << binding.binding;
			EXPECT_EQ(binding.count, 1u) << "binding " << binding.binding;
			slots.insert(binding.binding);
		}
		std::set<uint32_t> expected;
		for (uint32_t slot = SFE::DIFFUSE; slot <= SFE::FUR; ++slot) {
			expected.insert(slot);
		}
		EXPECT_EQ(slots, expected);
		EXPECT_EQ(layout.bindings.size(), expected.size());

		const auto writes = Render::materialTextureWrites(Render::DescriptorSetHandle{}, ComponentsModule::Materials{});
		std::set<uint32_t> written;
		for (const auto& write : writes) {
			written.insert(write.binding);
			EXPECT_EQ(write.images.size(), 1u) << "binding " << write.binding;
		}
		EXPECT_EQ(written, expected);
		EXPECT_EQ(writes.size(), expected.size()) << "a binding written twice";
	}

	// The ground is a draw group of its own: two entities alike in mesh, shaders and textures, one of them the ground,
	// are drawn in two groups, the ground's Ground and the other's Solid; once it is the ground no more, they share one.
	TEST(EngineTest, AGroundMaterialDrawsInAGroupOfItsOwn) {
		auto& registry = ECSHandler::registry();
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();

		constexpr uint32_t kMesh = (1u << 21) + 23;
		MaterialComponent material;
		const auto plain = spawn(kMesh, material);
		material.ground = true;
		const auto ground = spawn(kMesh, material);
		const Finally takeOut([plain, ground] {
			ECSHandler::destroyEntity(plain);
			ECSHandler::destroyEntity(ground);
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the two were not drawn in two groups";

		bool groundGroup = false;
		bool solidGroup = false;
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount == 0 || group.vertexShader != ComponentsModule::DefaultGBufferVS
				|| group.fragmentShader != ComponentsModule::DefaultGBufferSolidFS) {
				continue;
			}
			groundGroup |= group.drawClass == DrawClass::Ground;
			solidGroup |= group.drawClass == DrawClass::Solid;
		}
		EXPECT_TRUE(groundGroup) << "no Ground group of the plain shaders";
		EXPECT_TRUE(solidGroup) << "no Solid group of the plain shaders";

		registry.pinComponent<MaterialComponent>(ground)->ground = false;
		SystemsModule::TasksManager::instance()->notify({ ground, SystemsModule::MATERIAL_UPDATED });
		step(2);
		EXPECT_EQ(scene.batchesOfMesh(GpuScene::List::GBuffer, kMesh), 1u) << "no longer the ground, it is still drawn apart";
		EXPECT_TRUE(scene.validate());
	}

	// What the game relies on in place of reaching into the renderer's scene: a material changed with no event is not
	// taken up, and after MATERIAL_UPDATED the next frame draws it -- the table then holds the changed one, and the one
	// before is let go of.
	TEST(EngineTest, MaterialUpdatedTakesTheChangedMaterialOnTheNextFrame) {
		auto& registry = ECSHandler::registry();
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		auto& materials = renderSystem->materials();

		constexpr uint32_t kMesh = (1u << 21) + 29;
		MaterialComponent material;
		material.user[0] = Math::Vec4{ 0.375f, 0.5f, 0.625f, 0.75f };
		const auto entity = spawn(kMesh, material);
		const Finally takeOut([entity] {
			ECSHandler::destroyEntity(entity);
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 1), 1u) << "the entity never reached the scene, so nothing below is tested";
		step(3);

		// Held for a moment beside the scene's references: a new entry when the scene holds none of it.
		const auto isNew = [&](const MaterialComponent& probe) {
			const size_t before = materials.liveEntries();
			const auto index = materials.acquire(probe);
			const bool fresh = materials.liveEntries() == before + 1;
			materials.release(index);
			return fresh;
		};
		const auto before = *registry.pinComponent<const MaterialComponent>(entity);
		EXPECT_FALSE(isNew(before)) << "the scene does not hold the material it was spawned with";

		registry.pinComponent<MaterialComponent>(entity)->user[1].w = 0.875f;
		const auto changed = *registry.pinComponent<const MaterialComponent>(entity);
		step();
		EXPECT_TRUE(isNew(changed)) << "a change with no event was taken up";
		EXPECT_FALSE(isNew(before));

		SystemsModule::TasksManager::instance()->notify({ entity, SystemsModule::MATERIAL_UPDATED });
		step();
		EXPECT_FALSE(isNew(changed)) << "the next frame after MATERIAL_UPDATED does not draw the changed material";
		EXPECT_TRUE(isNew(before)) << "the material before the change is still held";
	}

	// A model bound again keeps every field changed on its meshes' materials since, with none excepted: the application's
	// lanes and the ground (a coat, a ghost's wrist, a soak line, a ground), the name, solidGlass (a ghost), castsShadow
	// (an outline, a web, a flame), dissolve (a withered plant), thickness, translucency, edgeFade, fillLight and skin (a character's). A field
	// nobody changed still is the model's.
	TEST(EngineTest, AReBindKeepsWhatWasChanged) {
		auto& registry = ECSHandler::registry();
		constexpr const char* kPath = "models/test_anim.fbx";
		const auto entity = PropertiesModule::PropertiesSystem::spawnModel(kPath, {}, Math::Vec3{ 1.f }, {});
		const Finally takeOut([entity] {
			ECSHandler::destroyEntity(entity);
			step();
		});
		step();

		const std::array<Math::Vec4, 2> lanes{ Math::Vec4{ 1.f, 2.f, 3.f, 4.f }, Math::Vec4{ 5.f, 6.f, 7.f, -8.f } };
		std::vector<MaterialComponent> given;
		{
			auto mesh = registry.pinComponent<MeshComponent>(entity);
			ASSERT_TRUE(mesh) << kPath << " was spawned without meshes";
			ASSERT_FALSE(mesh->meshMaterials.empty()) << kPath << " was bound without mesh materials";
			given = mesh->meshGiven;
			ASSERT_EQ(given.size(), mesh->meshMaterials.size());
			for (auto& material : mesh->meshMaterials) {
				material.user = lanes;
				material.ground = true;
				material.name += " renamed";
				material.solidGlass = !material.solidGlass;
				material.castsShadow = !material.castsShadow;
				material.dissolve = 0.5f;
				material.thickness += 0.25f;
				material.translucency = 0.4f;
				material.edgeFade = !material.edgeFade;
				material.fillLight = !material.fillLight;
				material.skin = 1.f - material.skin;
				material.transmission = 0.25f;
			}
		}
		SystemsModule::TasksManager::instance()->notify({ entity, SystemsModule::MATERIAL_UPDATED });
		step();

		PropertiesModule::ModelBinding::bind(entity);
		step();

		const auto mesh = registry.pinComponent<const MeshComponent>(entity);
		ASSERT_TRUE(mesh);
		ASSERT_EQ(mesh->meshMaterials.size(), given.size());
		for (size_t i = 0; i < given.size(); ++i) {
			const auto& material = mesh->meshMaterials[i];
			EXPECT_TRUE(material.user == lanes) << "mesh " << i << ": the lanes were dropped";
			EXPECT_TRUE(material.ground) << "mesh " << i << ": the ground was dropped";
			EXPECT_EQ(material.name, given[i].name + " renamed") << "mesh " << i << ": the name was dropped";
			EXPECT_EQ(material.solidGlass, !given[i].solidGlass) << "mesh " << i << ": solidGlass was dropped";
			EXPECT_EQ(material.castsShadow, !given[i].castsShadow) << "mesh " << i << ": castsShadow was dropped";
			EXPECT_EQ(material.dissolve, 0.5f) << "mesh " << i << ": dissolve was dropped";
			EXPECT_EQ(material.thickness, given[i].thickness + 0.25f) << "mesh " << i << ": thickness was dropped";
			EXPECT_EQ(material.translucency, 0.4f) << "mesh " << i << ": translucency was dropped";
			EXPECT_EQ(material.edgeFade, !given[i].edgeFade) << "mesh " << i << ": edgeFade was dropped";
			EXPECT_EQ(material.fillLight, !given[i].fillLight) << "mesh " << i << ": fillLight was dropped";
			EXPECT_EQ(material.skin, 1.f - given[i].skin) << "mesh " << i << ": skin was dropped";
			EXPECT_EQ(material.transmission, 0.25f) << "mesh " << i << ": transmission was dropped";
			EXPECT_EQ(material.roughness, given[i].roughness) << "mesh " << i << ": an unchanged field left the model's";
		}
	}

	// Bound to its model again (its textures read finer), a thing whose joints something turned stays as it was turned; one of
	// other bones than it had rests as they do.
	TEST(EngineTest, AReBindKeepsThePose) {
		auto& registry = ECSHandler::registry();
		constexpr const char* kPath = "models/test_anim.fbx";
		auto* model = AssetsModule::ModelLoader::instance()->load(kPath);
		ASSERT_NE(model, nullptr);
		const auto entity = PropertiesModule::PropertiesSystem::spawnModel(kPath, {}, Math::Vec3{ 1.f }, {});
		const Finally takeOut([entity] {
			ECSHandler::destroyEntity(entity);
			step();
		});
		Math::Mat4 rest, turned{ 1.f };
		turned[3] = Math::Vec4{ 1.f, 2.f, 3.f, 1.f };
		{
			auto bones = registry.pinComponent<ComponentsModule::ArmatureBonesComponent>(entity);
			ASSERT_TRUE(bones && !bones->boneMatrices.empty()) << kPath << " was spawned without bones";
			rest = bones->boneMatrices[0];
			bones->boneMatrices[0] = turned;
		}
		const auto first = [&] { return registry.pinComponent<const ComponentsModule::ArmatureBonesComponent>(entity)->boneMatrices[0]; };
		PropertiesModule::ModelBinding::setModel(entity, *model);
		EXPECT_EQ(first()[3].y, turned[3].y) << "the pose was dropped";

		registry.pinComponent<ComponentsModule::ArmatureComponent>(entity)->armature.bones[0].name += " another";
		PropertiesModule::ModelBinding::setModel(entity, *model);
		EXPECT_EQ(first()[3].y, rest[3].y) << "a pose of other bones was kept";
	}

	// A cut-out bounding a body (MaterialComponent::thickness) carries bit 256 of the map mask, which turns its back faces'
	// normals round and lets no sun through, and is an entry of its own beside the same material as a thin leaf.
	TEST(MaterialTable, AThickCutOutHasItsBitAndAnEntryOfItsOwn) {
		Render::GpuMaterialTable table;
		MaterialComponent leaf;
		leaf.alphaCutoff = 0.5f;
		auto needles = leaf;
		needles.thickness = 0.1f;
		const auto leafIndex = table.acquire(leaf);
		const auto needlesIndex = table.acquire(needles);
		EXPECT_NE(leafIndex, needlesIndex);
		EXPECT_NE(static_cast<uint32_t>(table.entry(needlesIndex).mapMask + 0.5f) & 256u, 0u);
		EXPECT_FLOAT_EQ(table.entry(needlesIndex).fur2[3], 0.1f);
		EXPECT_EQ(static_cast<uint32_t>(table.entry(leafIndex).mapMask + 0.5f) & 256u, 0u);
		table.release(leafIndex);
		table.release(needlesIndex);
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// Crossed cards that fade turned edge-on (MaterialComponent::edgeFade) carry bit 512 of the map mask, which
	// sfe_gbuffer_masked.glsl dissolves them by, and are an entry of their own beside the same cut-out that does not.
	TEST(MaterialTable, AnEdgeFadeCutOutHasItsBitAndAnEntryOfItsOwn) {
		Render::GpuMaterialTable table;
		MaterialComponent leaf;
		leaf.alphaCutoff = 0.5f;
		auto cards = leaf;
		cards.edgeFade = true;
		const auto leafIndex = table.acquire(leaf);
		const auto cardsIndex = table.acquire(cards);
		EXPECT_NE(leafIndex, cardsIndex);
		EXPECT_NE(static_cast<uint32_t>(table.entry(cardsIndex).mapMask + 0.5f) & 512u, 0u);
		EXPECT_EQ(static_cast<uint32_t>(table.entry(leafIndex).mapMask + 0.5f) & 512u, 0u);
		table.release(leafIndex);
		table.release(cardsIndex);
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// A node's glTF extras "edgeFade" make its cut-outs fade edge-on: not its opaque parts, and not a node that does not
	// say so or says 0.
	TEST(EngineTest, ANodesExtrasMakeItsCutOutsFadeEdgeOn) {
		const auto file = std::filesystem::temp_directory_path() / "sfe_edge_fade.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"},
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "materials": [{"name": "cards", "alphaMode": "MASK"}, {"name": "bark"}, {"name": "leaf", "alphaMode": "MASK"},
               {"name": "off", "alphaMode": "MASK"}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}, {"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 3}]}],
 "nodes": [{"name": "crown", "mesh": 0, "extras": {"edgeFade": 1}}, {"name": "bush", "mesh": 1},
           {"name": "said no", "mesh": 2, "extras": {"edgeFade": 0}}],
 "scenes": [{"nodes": [0, 1, 2]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, bool> seen; // a material's name: whether it fades edge-on
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = node.value.material.edgeFade;
			}
		}
		ASSERT_EQ(seen.size(), 4u);
		EXPECT_TRUE(seen["cards"]);
		EXPECT_FALSE(seen["bark"]);
		EXPECT_FALSE(seen["leaf"]);
		EXPECT_FALSE(seen["off"]);
	}

	// How much of the light behind a material comes through it (MaterialComponent::translucency) is its entry's relief2.x, and
	// a sheet that lets any through carries bit 16 of the map mask, by which it is shaded as one: not by being cut out, nor
	// where it bounds a body.
	TEST(MaterialTable, LightThroughIsItsOwnNumberNotTheCutOuts) {
		Render::GpuMaterialTable table;
		MaterialComponent fence;
		fence.alphaCutoff = 0.5f;
		auto leaf = fence;
		leaf.translucency = 0.7f;
		auto bough = leaf;
		bough.thickness = 0.1f;
		MaterialComponent blade;
		blade.translucency = 0.7f;
		const auto thin = [&](const uint32_t index) { return (static_cast<uint32_t>(table.entry(index).mapMask + 0.5f) & 16u) != 0u; };
		const auto fenceIndex = table.acquire(fence), leafIndex = table.acquire(leaf), boughIndex = table.acquire(bough), bladeIndex = table.acquire(blade);
		EXPECT_NE(fenceIndex, leafIndex);
		EXPECT_FALSE(thin(fenceIndex)) << "a cut-out taken for a thin sheet";
		EXPECT_EQ(table.entry(fenceIndex).relief2[0], 0.f);
		EXPECT_TRUE(thin(leafIndex));
		EXPECT_FLOAT_EQ(table.entry(leafIndex).relief2[0], 0.7f);
		EXPECT_FALSE(thin(boughIndex)) << "a body taken for a thin sheet";
		EXPECT_FLOAT_EQ(table.entry(boughIndex).relief2[0], 0.7f);
		EXPECT_TRUE(thin(bladeIndex)) << "a thin sheet has to be cut out no more";
		for (const auto index : { fenceIndex, leafIndex, boughIndex, bladeIndex }) {
			table.release(index);
		}
	}

	// A material whose own light is a fill of its shade (MaterialComponent::fillLight) carries bit 1024 of the map mask,
	// which the surfaces hand on in the emissive target's alpha for the lighting to dim that light with the sky's, and is an
	// entry of its own beside the same material whose light glows.
	TEST(MaterialTable, AFillLightHasItsBitAndAnEntryOfItsOwn) {
		Render::GpuMaterialTable table;
		MaterialComponent lamp;
		lamp.emissive = Math::Vec3{ 0.2f, 0.3f, 0.4f };
		auto leaf = lamp;
		leaf.fillLight = true;
		const auto lampIndex = table.acquire(lamp);
		const auto leafIndex = table.acquire(leaf);
		EXPECT_NE(lampIndex, leafIndex);
		EXPECT_NE(static_cast<uint32_t>(table.entry(leafIndex).mapMask + 0.5f) & 1024u, 0u);
		EXPECT_EQ(static_cast<uint32_t>(table.entry(lampIndex).mapMask + 0.5f) & 1024u, 0u);
		table.release(lampIndex);
		table.release(leafIndex);
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// A fill with no picture of its own carries bit 2048 as well as 1024, which the surfaces, the voxels and the impostors
	// read to light its shade in the colour the surface is drawn in (sfeGBufferOwnFill): a thing coloured by its numbers
	// and the application's hook keeps its colours in the shade. A fill with a picture in its EMISSIVE slot is that picture
	// (a drawn crown's), and a glow is none.
	TEST(MaterialTable, AFillWithNoPictureOfItsOwnIsInTheSurfacesColour) {
		Render::GpuMaterialTable table;
		MaterialComponent piece;
		piece.emissive = Math::Vec3{ 0.3f, 0.3f, 0.3f };
		piece.fillLight = true;
		::AssetsModule::Texture picture;
		picture.texture = Render::TextureHandle{ 7 };
		auto crown = piece;
		crown.materials.addMaterial({ SFE::EMISSIVE, &picture, 0 });
		auto lamp = piece;
		lamp.fillLight = false;
		const auto bits = [&](const uint32_t index) { return static_cast<uint32_t>(table.entry(index).mapMask + 0.5f); };
		const auto pieceIndex = table.acquire(piece);
		const auto crownIndex = table.acquire(crown);
		const auto lampIndex = table.acquire(lamp);
		EXPECT_NE(bits(pieceIndex) & 2048u, 0u) << "a fill with no picture of its own";
		EXPECT_NE(bits(pieceIndex) & 1024u, 0u) << "a fill with no picture is still a fill";
		EXPECT_NE(bits(crownIndex) & 1024u, 0u) << "a fill with a picture";
		EXPECT_EQ(bits(crownIndex) & 2048u, 0u) << "a fill with a picture is in the picture's colour";
		EXPECT_EQ(bits(lampIndex) & (1024u | 2048u), 0u) << "a glow";
		table.release(pieceIndex);
		table.release(crownIndex);
		table.release(lampIndex);
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// A node's glTF extras "fillLight" make the own light of each of its materials a fill of its shade, cut-out or not (a
	// crown's leaves and its bark): not a node that does not say so or says 0.
	TEST(EngineTest, ANodesExtrasMakeItsOwnLightAFill) {
		const auto file = std::filesystem::temp_directory_path() / "sfe_fill_light.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"},
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "materials": [{"name": "leaves", "alphaMode": "MASK", "emissiveFactor": [0.1, 0.1, 0.1]},
               {"name": "bark", "emissiveFactor": [0.1, 0.1, 0.1]}, {"name": "lamp", "emissiveFactor": [1, 1, 1]},
               {"name": "off", "emissiveFactor": [0.1, 0.1, 0.1]}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}, {"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 3}]}],
 "nodes": [{"name": "crown", "mesh": 0, "extras": {"fillLight": 1}}, {"name": "lantern", "mesh": 1},
           {"name": "said no", "mesh": 2, "extras": {"fillLight": 0}}],
 "scenes": [{"nodes": [0, 1, 2]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, bool> seen; // a material's name: whether its own light is a fill
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = node.value.material.fillLight;
			}
		}
		ASSERT_EQ(seen.size(), 4u);
		EXPECT_TRUE(seen["leaves"]);
		EXPECT_TRUE(seen["bark"]);
		EXPECT_FALSE(seen["lamp"]);
		EXPECT_FALSE(seen["off"]);
	}

	// An entry carries how much of its material is skin (MaterialComponent::skin), 0 to 1, and only that: a brown material
	// nobody said is skin is none, however warm its colour, and an entry of its own beside the same material as skin. Below
	// none is none and over all is all, so a skin below none shares the plain material's entry.
	TEST(MaterialTable, EntryCarriesTheSkinAndNothingElseIsSkin) {
		Render::GpuMaterialTable table;
		MaterialComponent earth;
		earth.tint = Math::Vec3{ 0.30f, 0.15f, 0.06f };
		auto face = earth;
		face.skin = 1.f;
		auto half = earth;
		half.skin = 0.5f;
		auto over = earth;
		over.skin = 4.f;
		auto under = earth;
		under.skin = -1.f;
		std::vector<uint32_t> held;
		const auto acquire = [&](const MaterialComponent& material) {
			held.push_back(table.acquire(material));
			return held.back();
		};
		const auto earthIndex = acquire(earth);
		const auto faceIndex = acquire(face);
		const auto halfIndex = acquire(half);
		const auto overIndex = acquire(over);
		const auto underIndex = acquire(under);
		EXPECT_EQ(table.entry(earthIndex).skin, 0.f) << "a brown material taken for skin";
		EXPECT_EQ(table.entry(faceIndex).skin, 1.f);
		EXPECT_EQ(table.entry(halfIndex).skin, 0.5f);
		EXPECT_EQ(table.entry(overIndex).skin, 1.f) << "more than all of it skin";
		EXPECT_EQ(table.entry(underIndex).skin, 0.f) << "less than none of it skin";
		EXPECT_NE(earthIndex, faceIndex) << "skin not told apart";
		EXPECT_NE(faceIndex, halfIndex) << "half skin not told apart";
		EXPECT_EQ(overIndex, faceIndex) << "over all is all";
		EXPECT_EQ(underIndex, earthIndex) << "below none is none";
		EXPECT_EQ(table.entry(acquire(MaterialComponent{})).skin, 0.f) << "a plain material taken for skin";
		for (const auto index : held) {
			table.release(index);
		}
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// A node's glTF extras "skin" say how much of each of its materials is skin, held to 0..1. A node that does not say so
	// has none, a brown one too, and one that says 0 none.
	TEST(EngineTest, ANodesExtrasSayHowMuchOfItIsSkin) {
		const auto file = std::filesystem::temp_directory_path() / "sfe_skin.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"},
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "materials": [{"name": "face", "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.5, 0.4, 1]}},
               {"name": "earth", "pbrMetallicRoughness": {"baseColorFactor": [0.3, 0.15, 0.06, 1]}},
               {"name": "half"}, {"name": "over"}, {"name": "off", "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.5, 0.4, 1]}}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 3}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 4}]}],
 "nodes": [{"name": "head", "mesh": 0, "extras": {"skin": 1}}, {"name": "ground", "mesh": 1},
           {"name": "lip", "mesh": 2, "extras": {"skin": 0.5}}, {"name": "much", "mesh": 3, "extras": {"skin": 3}},
           {"name": "said no", "mesh": 4, "extras": {"skin": 0}}],
 "scenes": [{"nodes": [0, 1, 2, 3, 4]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, float> seen; // a material's name: how much of its component is skin
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = ComponentsModule::fromAssetMaterial(node.value.material).skin;
			}
		}
		ASSERT_EQ(seen.size(), 5u);
		EXPECT_EQ(seen["face"], 1.f);
		EXPECT_EQ(seen["earth"], 0.f) << "a brown material without a word taken for skin";
		EXPECT_FLOAT_EQ(seen["half"], 0.5f);
		EXPECT_EQ(seen["over"], 1.f) << "more than all of it skin";
		EXPECT_EQ(seen["off"], 0.f) << "a skin tone that said no taken for skin";
	}

	// No shader of the engine's takes a surface for skin by its colour: every call of sfeUserSkin, the application's say in
	// how much a texel of skin scatters, is on a line that gives it the material's own skin (SfeMaterial::skin), and the
	// G-buffer's surface has one.
	TEST(MaterialTable, NoShaderTakesSkinByItsColour) {
		const auto dir = FileSystem::resolve("shaders/sfe.glsl").parent_path();
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir.string();
		size_t weighed = 0;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) {
			const auto ext = entry.path().extension().string();
			if (!entry.is_regular_file() || (ext != ".glsl" && ext != ".fs" && ext != ".vs" && ext != ".tesc" && ext != ".tese")) {
				continue;
			}
			std::ifstream in(entry.path(), std::ios::binary);
			std::string line;
			for (int number = 1; std::getline(in, line); ++number) {
				const auto code = line.substr(0, line.find("//"));
				if (code.find("sfeUserSkin(") == std::string::npos || code.find("float sfeUserSkin(") != std::string::npos) {
					continue;
				}
				EXPECT_NE(code.find("pc.skin"), std::string::npos)
					<< entry.path().filename().string() << ":" << number << " takes skin by its colour: " << line;
				weighed += entry.path().filename() == "sfe_gbuffer_surface.glsl" ? 1 : 0;
			}
		}
		EXPECT_GE(weighed, 1u) << "the G-buffer's surface scatters under no skin at all";
	}

	// A glTF material is thick exactly when it is a cut-out with a thickness under it (KHR_materials_volume): a cut-out
	// without one is a thin leaf, and an opaque material with one no cut-out at all.
	TEST(EngineTest, AGltfCutOutWithAThicknessLoadsThick) {
		const auto file = std::filesystem::temp_directory_path() / "sfe_thick_cutout.gltf";
		// Three meshes of one triangle each over the same three points, a material each.
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"}, "extensionsUsed": ["KHR_materials_volume"],
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "materials": [
  {"name": "needles", "alphaMode": "MASK", "extensions": {"KHR_materials_volume": {"thicknessFactor": 0.5}}},
  {"name": "leaf", "alphaMode": "MASK"},
  {"name": "stone", "extensions": {"KHR_materials_volume": {"thicknessFactor": 0.5}}}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]}],
 "nodes": [{"name": "needles", "mesh": 0}, {"name": "leaf", "mesh": 1}, {"name": "stone", "mesh": 2}],
 "scenes": [{"nodes": [0, 1, 2]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, std::pair<bool, bool>> seen; // a material's name: whether it is cut out, whether thick
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = { node.value.material.alphaCutout, node.value.material.thickness > 0.f };
			}
		}
		ASSERT_EQ(seen.size(), 3u);
		EXPECT_EQ(seen["needles"], std::make_pair(true, true));
		EXPECT_EQ(seen["leaf"], std::make_pair(true, false));
		EXPECT_EQ(seen["stone"], std::make_pair(false, false));
	}

	// A glTF material lets through the share of the light its file says (KHR_materials_diffuse_transmission), each its own; one
	// that says nothing, cut out or not, none.
	TEST(EngineTest, AGltfMaterialLetsThroughTheLightItsFileSays) {
		const auto file = std::filesystem::temp_directory_path() / "sfe_light_through.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"}, "extensionsUsed": ["KHR_materials_diffuse_transmission"],
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "materials": [
  {"name": "never used"},
  {"name": "leaf", "alphaMode": "MASK", "extensions": {"KHR_materials_diffuse_transmission": {"diffuseTransmissionFactor": 0.7}}},
  {"name": "fence", "alphaMode": "MASK"},
  {"name": "paper", "extensions": {"KHR_materials_diffuse_transmission": {"diffuseTransmissionFactor": 0.25}}}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 3}, {"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]}],
 "nodes": [{"name": "tree", "mesh": 0}, {"name": "fence", "mesh": 1}],
 "scenes": [{"nodes": [0, 1]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, float> seen; // a material's name: the share it lets through
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = node.value.material.translucency;
			}
		}
		ASSERT_EQ(seen.size(), 3u);
		EXPECT_FLOAT_EQ(seen["leaf"], 0.7f);
		EXPECT_FLOAT_EQ(seen["paper"], 0.25f);
		EXPECT_EQ(seen["fence"], 0.f);
	}

	// A thick cut-out's thickness texture (KHR_materials_volume) is read into the subsurface's place, where the G-buffer
	// takes how thick the body is at each texel and lets no light through where it is as thick as it gets (sfeThrough);
	// one with no texture has none there, and a thin leaf none.
	TEST(EngineTest, AThickCutOutsThicknessTextureIsReadIntoTheSubsurfacePlace) {
		const auto dir = std::filesystem::temp_directory_path();
		std::filesystem::copy_file(FileSystem::resolve("white.png"), dir / "sfe_thick_map.png", std::filesystem::copy_options::overwrite_existing);
		const auto file = dir / "sfe_thick_map.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"}, "extensionsUsed": ["KHR_materials_volume"],
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "images": [{"uri": "sfe_thick_map.png"}], "textures": [{"source": 0}],
 "materials": [
  {"name": "mapped", "alphaMode": "MASK", "extensions": {"KHR_materials_volume": {"thicknessFactor": 0.3, "thicknessTexture": {"index": 0}}}},
  {"name": "even", "alphaMode": "MASK", "extensions": {"KHR_materials_volume": {"thicknessFactor": 0.3}}},
  {"name": "leaf", "alphaMode": "MASK"}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 1}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 2}]}],
 "nodes": [{"name": "mapped", "mesh": 0}, {"name": "even", "mesh": 1}, {"name": "leaf", "mesh": 2}],
 "scenes": [{"nodes": [0, 1, 2]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, std::string> seen; // a material's name: the file in its subsurface's place, if any
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				auto material = node.value.material;
				const auto* map = material.tryGetTexture(SUBSURFACE);
				seen[material.name] = map ? std::filesystem::path(map->path).filename().string() : "";
			}
		}
		ASSERT_EQ(seen.size(), 3u);
		EXPECT_EQ(seen["mapped"], "sfe_thick_map.png");
		EXPECT_EQ(seen["even"], "");
		EXPECT_EQ(seen["leaf"], "");
	}
	// A relief reaches the shaders as it was set: its depth, mid, steps and shade, its switches as flags (1
	// parallax, 2 depth offset, 4 displaced), its edge and its reach, and the tiling; a material without depth carries
	// none of it, whatever else its relief says, and is tiled once. Displaced only where the default vertex shader draws
	// it and it is not the ground: the tessellation is made for that shader's outputs alone.
	TEST(MaterialTable, EntryCarriesTheRelief) {
		Render::GpuMaterialTable table;
		MaterialComponent relief;
		relief.relief.depth = 0.04f;
		relief.relief.mid = 0.3f;
		relief.relief.steps = 40.f;
		relief.relief.shade = 0.5f;
		relief.relief.parallax = true;
		relief.relief.depthOffset = true;
		relief.relief.displace = true;
		relief.relief.edgePixels = 6.f;
		relief.relief.far = 25.f;
		relief.uvScale = { 3.f, 1.5f };
		const auto index = table.acquire(relief);
		const auto entry = table.entry(index);
		EXPECT_FLOAT_EQ(entry.relief[0], 0.04f);
		EXPECT_FLOAT_EQ(entry.relief[1], 0.3f);
		EXPECT_FLOAT_EQ(entry.relief[2], 40.f);
		EXPECT_FLOAT_EQ(entry.relief[3], 0.5f);
		EXPECT_FLOAT_EQ(entry.relief2[0], 0.f) << "unused: the height map's channel is in channels";
		EXPECT_FLOAT_EQ(entry.relief2[1], 7.f);
		EXPECT_FLOAT_EQ(entry.relief2[2], 6.f);
		EXPECT_FLOAT_EQ(entry.relief2[3], 25.f);
		EXPECT_FLOAT_EQ(entry.uvScale[0], 3.f);
		EXPECT_FLOAT_EQ(entry.uvScale[1], 1.5f);

		auto ownShader = relief;
		ownShader.vertexShader = "shaders/own.vs";
		const auto ownIndex = table.acquire(ownShader);
		EXPECT_FLOAT_EQ(table.entry(ownIndex).relief2[1], 3.f) << "displaced under a vertex shader of its own";
		auto ground = relief;
		ground.ground = true;
		const auto groundIndex = table.acquire(ground);
		EXPECT_FLOAT_EQ(table.entry(groundIndex).relief2[1], 3.f) << "the ground displaced";

		MaterialComponent flat;
		flat.relief.displace = true;
		flat.relief.shade = 1.f;
		const auto flatIndex = table.acquire(flat);
		const auto none = table.entry(flatIndex);
		for (size_t i = 0; i < 4; ++i) {
			EXPECT_EQ(none.relief[i], 0.f) << "relief " << i;
			EXPECT_EQ(none.relief2[i], 0.f) << "relief2 " << i;
		}
		EXPECT_EQ(none.uvScale[0], 1.f);
		EXPECT_EQ(none.uvScale[1], 1.f);
		for (const auto held : { index, ownIndex, groundIndex, flatIndex }) {
			table.release(held);
		}
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// Which channel of its texture each map is read from reaches the shaders (SfeMaterial::channels, two bits a map): the
	// slot's own where none is named -- roughness green, metalness blue, the rest red, a normal map's rgb -- and the ones
	// named where they are: a ground's normal's x and y in red and green with its roughness in blue and its occlusion in
	// alpha, its height in its albedo's alpha, the same picture in several slots. Materials that differ in their channels
	// alone are told apart.
	TEST(MaterialTable, EntryCarriesEachMapsChannel) {
		Render::GpuMaterialTable table;
		const auto bits = [&](const uint32_t index) { return static_cast<uint32_t>(table.entry(index).channels); };
		const auto plainIndex = table.acquire(MaterialComponent{});
		EXPECT_EQ(bits(plainIndex), (1u << 5) | (2u << 7)) << "roughness green, metalness blue, the rest red, a normal's rgb";

		// Two pictures, as the device holds them: a slot names the picture.
		::AssetsModule::Texture albedo;
		albedo.texture = Render::TextureHandle{ 7 };
		::AssetsModule::Texture packed;
		packed.texture = Render::TextureHandle{ 8 };
		MaterialComponent ground;
		const auto add = [&](const int slot, const ::AssetsModule::Texture& texture, const std::string_view letters) {
			ComponentsModule::MaterialData data{ slot, &texture, 0 };
			ASSERT_TRUE(SFE::MapChannels::read(letters, data.channels)) << letters;
			ground.materials.addMaterial(data);
		};
		add(SFE::DIFFUSE, albedo, "");
		add(SFE::HEIGHT, albedo, "a");
		add(SFE::NORMALS, packed, "rg");
		add(SFE::ROUGHNESS, packed, "b");
		add(SFE::OCCLUSION, packed, "a");
		const auto groundIndex = table.acquire(ground);
		EXPECT_EQ(bits(groundIndex), 0u | (1u << 2) | 16u | (2u << 5) | (2u << 7) | (3u << 11) | (3u << 13))
			<< "the normal's x red and y green, roughness blue, metalness its own, occlusion and height alpha";

		auto asTheyAre = ground;
		for (uint8_t i = 0; i < asTheyAre.materials.materialsCount; ++i) {
			asTheyAre.materials.material[i].channels = {};
		}
		const auto asTheyAreIndex = table.acquire(asTheyAre);
		EXPECT_NE(asTheyAreIndex, groundIndex) << "the same pictures read another way share an entry";
		EXPECT_EQ(bits(asTheyAreIndex), bits(plainIndex));
		auto oneOfTheNormal = ground;
		for (uint8_t i = 0; i < oneOfTheNormal.materials.materialsCount; ++i) {
			if (oneOfTheNormal.materials.material[i].slot == SFE::NORMALS) {
				SFE::MapChannels::read("g", oneOfTheNormal.materials.material[i].channels);
			}
		}
		EXPECT_EQ(bits(table.acquire(oneOfTheNormal)) & 31u, 0u) << "a normal of one channel read as its rgb";
	}

	// Letters of rgba read as a map's channels, one or two of them; none the slot's own way; anything else leaves them as
	// they were.
	TEST(MaterialTable, MapChannelsAreReadFromLetters) {
		SFE::MapChannels channels;
		ASSERT_TRUE(SFE::MapChannels::read("ag", channels));
		EXPECT_EQ(channels.count, 2);
		EXPECT_EQ(channels.from[0], 3);
		EXPECT_EQ(channels.from[1], 1);
		EXPECT_EQ(channels.letters(), "ag");
		for (const char* wrong : { "rgb", "x", "R", "r g", "rgba" }) {
			EXPECT_FALSE(SFE::MapChannels::read(wrong, channels)) << wrong;
			EXPECT_EQ(channels.letters(), "ag") << wrong;
		}
		ASSERT_TRUE(SFE::MapChannels::read("", channels));
		EXPECT_TRUE(channels == SFE::MapChannels{});
	}

	// A node's glTF extras say which channels of their pictures its maps are read from: the normal's x and y, its height
	// from the alpha of the picture it is laid with; one for a map it has not is left out.
	TEST(EngineTest, ANodesExtrasSayWhichChannelsItsMapsAreReadFrom) {
		const auto dir = std::filesystem::temp_directory_path();
		std::filesystem::copy_file(FileSystem::resolve("white.png"), dir / "sfe_packed_map.png", std::filesystem::copy_options::overwrite_existing);
		const auto file = dir / "sfe_packed_map.gltf";
		std::ofstream(file, std::ios::binary | std::ios::trunc) << R"({
 "asset": {"version": "2.0"},
 "buffers": [{"byteLength": 36, "uri": "data:application/octet-stream;base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"}],
 "bufferViews": [{"buffer": 0, "byteLength": 36}],
 "accessors": [{"bufferView": 0, "componentType": 5126, "count": 3, "type": "VEC3", "min": [0, 0, 0], "max": [1, 1, 0]}],
 "images": [{"uri": "sfe_packed_map.png"}], "textures": [{"source": 0}],
 "materials": [{"name": "packed", "normalTexture": {"index": 0}}, {"name": "plain", "normalTexture": {"index": 0}}],
 "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "material": 0}]},
            {"primitives": [{"attributes": {"POSITION": 0}, "material": 1}]}],
 "nodes": [{"name": "packed", "mesh": 0, "extras": {"reliefDepth": "0.02", "reliefMap": "sfe_packed_map.png",
            "reliefChannels": "a", "normalChannels": "rg", "occlusionChannels": "a"}},
           {"name": "plain", "mesh": 1}],
 "scenes": [{"nodes": [0, 1]}], "scene": 0
})";
		const auto* model = AssetsModule::ModelLoader::instance()->load(file.string());
		ASSERT_NE(model, nullptr) << file.string() << " did not load";
		std::map<std::string, SFE::Material> seen;
		for (const auto& node : model->getMeshTree()) {
			if (!node.value.mesh.vertices.empty()) {
				seen[node.value.material.name] = node.value.material;
			}
		}
		ASSERT_EQ(seen.size(), 2u);
		auto& packed = seen["packed"];
		ASSERT_NE(packed.tryGetTexture(SFE::NORMALS), nullptr);
		ASSERT_NE(packed.tryGetTexture(SFE::HEIGHT), nullptr);
		EXPECT_EQ(packed.tryGetTexture(SFE::NORMALS)->channels.letters(), "rg");
		EXPECT_EQ(packed.tryGetTexture(SFE::HEIGHT)->channels.letters(), "a");
		EXPECT_EQ(packed.tryGetTexture(SFE::OCCLUSION), nullptr) << "a map it has not made by its channels";
		ASSERT_NE(seen["plain"].tryGetTexture(SFE::NORMALS), nullptr);
		EXPECT_EQ(seen["plain"].tryGetTexture(SFE::NORMALS)->channels.letters(), "");
		const auto component = ComponentsModule::fromAssetMaterial(packed);
		bool normal = false;
		for (uint8_t i = 0; i < component.materials.materialsCount; ++i) {
			if (component.materials.material[i].slot == SFE::NORMALS) {
				normal = true;
				EXPECT_EQ(component.materials.material[i].channels.letters(), "rg") << "the component's slot";
			}
		}
		EXPECT_TRUE(normal);
	}

	// Every map of one value the engine's shaders read is read from the channel its material names (sfeChannel): no line
	// takes a slot's red or green by itself.
	TEST(MaterialTable, NoShaderReadsAMapsChannelByItself) {
		const auto dir = FileSystem::resolve("shaders/sfe_material_table.glsl").parent_path();
		ASSERT_TRUE(std::filesystem::is_directory(dir)) << dir.string();
		const std::regex slot(R"(\b(texture_roughness|texture_metallic|texture_specular1|texture_occlusion|texture_fur)\b)");
		size_t reads = 0;
		for (const auto& entry : std::filesystem::directory_iterator(dir)) {
			const auto ext = entry.path().extension().string();
			if (!entry.is_regular_file() || (ext != ".glsl" && ext != ".fs" && ext != ".vs" && ext != ".tesc" && ext != ".tese")) {
				continue;
			}
			std::ifstream in(entry.path(), std::ios::binary);
			std::string line;
			for (int number = 1; std::getline(in, line); ++number) {
				if (!std::regex_search(line, slot) || line.find("uniform sampler2D") != std::string::npos) {
					continue;
				}
				++reads;
				EXPECT_NE(line.find("sfeChannel"), std::string::npos) << entry.path().filename().string() << ":" << number << ": " << line;
			}
		}
		EXPECT_GT(reads, 8u) << "the G-buffer's maps not found";
	}

	// Two materials share an entry exactly when their reliefs draw alike: another depth, mid, switch or tiling makes
	// another; with no depth, what the rest of the relief says draws nothing and they share one.
	TEST(MaterialTable, ReliefTellsMaterialsApart) {
		Render::GpuMaterialTable table;
		std::vector<uint32_t> held;
		const auto acquire = [&](const MaterialComponent& material) {
			held.push_back(table.acquire(material));
			return held.back();
		};
		MaterialComponent base;
		base.relief.depth = 0.02f;
		const auto first = acquire(base);
		EXPECT_EQ(acquire(base), first);
		auto deeper = base;
		deeper.relief.depth = 0.021f;
		EXPECT_NE(acquire(deeper), first) << "a millimetre deeper";
		auto mid = base;
		mid.relief.mid = 0.6f;
		EXPECT_NE(acquire(mid), first) << "another mid";
		auto displaced = base;
		displaced.relief.displace = true;
		EXPECT_NE(acquire(displaced), first) << "displaced";
		auto tiled = base;
		tiled.uvScale = { 2.f, 1.f };
		EXPECT_NE(acquire(tiled), first) << "tiled twice";
		auto inverted = base;
		inverted.relief.invert = true;
		EXPECT_NE(acquire(inverted), first) << "read the other way up";
		EXPECT_FLOAT_EQ(table.entry(held.back()).relief2[1], 9.f) << "its parallax and its heights the other way up";

		MaterialComponent flat;
		const auto flatIndex = acquire(flat);
		auto flatOther = flat;
		flatOther.relief.mid = 0.9f;
		flatOther.relief.displace = true;
		EXPECT_EQ(acquire(flatOther), flatIndex) << "a relief of no depth told apart";
		for (const auto index : held) {
			table.release(index);
		}
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// An entry carries a furred material's fur (SFE::Fur): its length, shells (whole, 1..64), density, thickness, droop,
	// root shade and reach. Without length, under a vertex shader of its own or on the ground it carries none: the
	// shells are drawn by the default vertex shader's own copy alone.
	TEST(MaterialTable, EntryCarriesTheFur) {
		Render::GpuMaterialTable table;
		MaterialComponent furred;
		furred.fur.length = 0.03f;
		furred.fur.shells = 12.6f;
		furred.fur.density = 900.f;
		furred.fur.thickness = 0.7f;
		furred.fur.droop = -0.4f;
		furred.fur.rootShade = 0.6f;
		furred.fur.far = 30.f;
		const auto index = table.acquire(furred);
		const auto entry = table.entry(index);
		EXPECT_FLOAT_EQ(entry.fur[0], 0.03f);
		EXPECT_FLOAT_EQ(entry.fur[1], 12.f);
		EXPECT_FLOAT_EQ(entry.fur[2], 900.f);
		EXPECT_FLOAT_EQ(entry.fur[3], 0.7f);
		EXPECT_FLOAT_EQ(entry.fur2[0], -0.4f);
		EXPECT_FLOAT_EQ(entry.fur2[1], 0.6f);
		EXPECT_FLOAT_EQ(entry.fur2[2], 30.f);

		auto many = furred;
		many.fur.shells = 500.f;
		const auto manyIndex = table.acquire(many);
		EXPECT_FLOAT_EQ(table.entry(manyIndex).fur[1], 64.f) << "more shells than are drawn";
		auto ownShader = furred;
		ownShader.vertexShader = "shaders/own.vs";
		auto ground = furred;
		ground.ground = true;
		MaterialComponent bare;
		bare.fur.shells = 30.f;
		bare.fur.droop = 1.f;
		std::vector<uint32_t> held{ index, manyIndex };
		for (const auto* none : { &ownShader, &ground, &bare }) {
			held.push_back(table.acquire(*none));
			const auto noFur = table.entry(held.back());
			for (size_t i = 0; i < 4; ++i) {
				EXPECT_EQ(noFur.fur[i], 0.f) << "fur " << i;
				EXPECT_EQ(noFur.fur2[i], 0.f) << "fur2 " << i;
			}
		}
		EXPECT_EQ(held[4], table.acquire(MaterialComponent{})) << "fur of no length told apart";
		held.push_back(held[4]);
		auto longer = furred;
		longer.fur.length = 0.031f;
		held.push_back(table.acquire(longer));
		EXPECT_NE(held.back(), index) << "a millimetre longer";
		auto thinner = furred;
		thinner.fur.thickness = 0.5f;
		held.push_back(table.acquire(thinner));
		EXPECT_NE(held.back(), index) << "thinner strands";
		for (const auto heldIndex : held) {
			table.release(heldIndex);
		}
		EXPECT_EQ(table.liveEntries(), 0u);
	}

	// A furred material is a draw group of its own, its shells' count in it (GeometryPass draws them over it): two
	// entities alike but for their fur are drawn in two groups, the furred one's with its shells.
	TEST(EngineTest, FurDrawsInAGroupOfItsOwnWithItsShells) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();

		constexpr uint32_t kMesh = (1u << 21) + 31;
		MaterialComponent material;
		const auto plain = spawn(kMesh, material);
		material.fur.length = 0.02f;
		material.fur.shells = 10.f;
		const auto furred = spawn(kMesh, material);
		const Finally takeOut([plain, furred] {
			ECSHandler::destroyEntity(plain);
			ECSHandler::destroyEntity(furred);
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the two were not drawn in two groups";

		bool furredGroup = false;
		bool plainGroup = false;
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount != 0 && group.vertexShader == ComponentsModule::DefaultGBufferVS) {
				(group.furShells == 10u ? furredGroup : plainGroup) |= group.furShells == 10u || group.furShells == 0u;
			}
		}
		EXPECT_TRUE(furredGroup) << "no group with its ten shells";
		EXPECT_TRUE(plainGroup) << "no group without fur";
		EXPECT_TRUE(scene.validate());
	}

	// A mesh hanging from bones is a draw group of its own, drawn by its shaders' skinning variant, and every other by the
	// variant without the skin's code: two entities alike but for that are drawn in two groups and cast in two.
	TEST(EngineTest, MeshesHangingFromBonesDrawApartWithTheSkin) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();

		constexpr uint32_t kMesh = (1u << 21) + 37;
		const MaterialComponent material;
		const auto rigid = spawn(kMesh, material);
		const auto skinned = spawn(kMesh, material, true);
		const Finally takeOut([rigid, skinned] {
			ECSHandler::destroyEntity(rigid);
			ECSHandler::destroyEntity(skinned);
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the two were not drawn in two groups";

		bool skinnedGroup = false;
		bool rigidGroup = false;
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount != 0 && group.vertexShader == ComponentsModule::DefaultGBufferVS
				&& group.fragmentShader == ComponentsModule::DefaultGBufferSolidFS) {
				(group.skinned ? skinnedGroup : rigidGroup) = true;
			}
		}
		EXPECT_TRUE(skinnedGroup) << "no group with the skin";
		EXPECT_TRUE(rigidGroup) << "no group without it";
		bool skinnedCaster = false;
		bool rigidCaster = false;
		for (const auto& group : scene.groups(GpuScene::List::Shadow)) {
			if (group.batchCount != 0) {
				(group.skinned ? skinnedCaster : rigidCaster) = true;
			}
		}
		EXPECT_TRUE(skinnedCaster) << "no caster group with the skin";
		EXPECT_TRUE(rigidCaster) << "no caster group without it";

		// The variant's name: the shader as it is with the skin, SFE_RIGID put after whatever variant it names without.
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", true), "shaders/g_buffer.vs");
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", false), "shaders/g_buffer.vs?SFE_RIGID");
		EXPECT_EQ(GpuScene::vertexVariant("shaders/x.vs?SFE_ROUND=1", false), "shaders/x.vs?SFE_ROUND=1&SFE_RIGID");
		// By the kind of vertex: a clustered group's the rigid one pulling its vertices, a skinned clustered group's the one
		// with the skin pulling them, their pipelines with no vertex input.
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", GpuScene::VertexKind::Rigid), "shaders/g_buffer.vs?SFE_RIGID");
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", GpuScene::VertexKind::Skinned), "shaders/g_buffer.vs");
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", GpuScene::VertexKind::Clustered), "shaders/g_buffer.vs?SFE_RIGID&SFE_CLUSTERED");
		EXPECT_TRUE(GpuScene::vertexLayout(GpuScene::VertexKind::Clustered).bindings.empty());
		EXPECT_TRUE(GpuScene::vertexLayout(GpuScene::VertexKind::Clustered).attributes.empty());
		EXPECT_EQ(GpuScene::vertexVariant("shaders/g_buffer.vs", GpuScene::VertexKind::ClusteredSkinned), "shaders/g_buffer.vs?SFE_CLUSTERED");
		EXPECT_TRUE(GpuScene::vertexLayout(GpuScene::VertexKind::ClusteredSkinned).attributes.empty());
		EXPECT_FALSE(GpuScene::vertexLayout(GpuScene::VertexKind::Rigid).attributes.empty());
		EXPECT_TRUE(scene.validate());
	}

	// A mesh with clusters in the registry's pool (RenderMeshData::clustered) is drawn by them: its G-buffer's and its casters'
	// groups apart from the same mesh drawn whole, each with the one batch the cluster pass writes its command into, its
	// copies under its first level alone (its clusters are its levels), where a mesh drawn whole is under each of its
	// levels. With Params Geometry/clusterDraw off the lists are built again and it is drawn whole.
	TEST(EngineTest, AMeshWithClustersIsDrawnByThem) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();

		constexpr uint32_t kWhole = (1u << 21) + 61;
		constexpr uint32_t kClustered = (1u << 21) + 71;
		const auto spawnLevels = [](const uint32_t mesh, const bool clustered) {
			const MaterialComponent material;
			const auto id = spawn(mesh, material);
			auto& drawn = ECSHandler::registry().pinComponent<MeshComponent>(id)->meshGraph.root().value;
			drawn.lodCount = 3;
			drawn.clustered = clustered;
			SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
			return id;
		};
		const auto whole = spawnLevels(kWhole, false);
		const auto clustered = spawnLevels(kClustered, true);
		bool& on = Params::value("Geometry", "clusterDraw", true);
		const bool wasOn = on;
		on = true;
		const Finally takeOut([whole, clustered, &on, wasOn] {
			on = wasOn;
			ECSHandler::destroyEntity(whole);
			ECSHandler::destroyEntity(clustered);
			step();
		});
		ASSERT_EQ(stepUntil(kWhole + 2, 1), 1u) << "the mesh drawn whole never reached the scene";
		ASSERT_EQ(stepUntil(kClustered, 1), 1u) << "the clustered mesh never reached the scene";

		EXPECT_EQ(scene.batchesOfMesh(GpuScene::List::GBuffer, kClustered + 1), 0u) << "a clustered copy under a coarser level";
		EXPECT_EQ(scene.batchesOfMesh(GpuScene::List::Shadow, kClustered + 1), 0u) << "a clustered caster under a coarser level";
		EXPECT_EQ(scene.batchesOfMesh(GpuScene::List::Shadow, kClustered), 1u);
		for (const auto list : { GpuScene::List::GBuffer, GpuScene::List::Shadow }) {
			const auto& groups = scene.groups(list);
			const auto clusteredGroups = scene.groupsOf(list, clustered);
			ASSERT_EQ(clusteredGroups.size(), 1u);
			const auto& group = groups[clusteredGroups.front()];
			EXPECT_TRUE(group.clustered);
			EXPECT_FALSE(group.skinned);
			ASSERT_LT(group.clusterBatch, group.batchCount) << "no batch for the cluster pass's command";
			EXPECT_EQ(GpuScene::vertexKind(group), GpuScene::VertexKind::Clustered);
			for (const auto index : scene.groupsOf(list, whole)) {
				EXPECT_FALSE(groups[index].clustered);
				EXPECT_NE(index, clusteredGroups.front()) << "drawn whole and by clusters in one group";
			}
		}
		EXPECT_TRUE(scene.validate());

		// Off: built again, drawn whole under each level.
		on = false;
		ASSERT_EQ(stepUntil(kClustered + 2, 1), 1u) << "with clusterDraw off the clustered mesh is not drawn under its levels";
		for (const auto list : { GpuScene::List::GBuffer, GpuScene::List::Shadow }) {
			for (const auto index : scene.groupsOf(list, clustered)) {
				EXPECT_FALSE(scene.groups(list)[index].clustered);
			}
		}
		EXPECT_TRUE(scene.validate());
	}

	// An entity's words reach its G-buffer shader only where it holds some (EntityUser) or its vertex shader is the
	// material's own, which may make its own; every other entity is drawn by the variant that reads none. Two entities
	// alike but for words are drawn in two groups, one whose words go joins the other's, and one whose material names a
	// vertex shader of its own is drawn as one with words.
	TEST(EngineTest, EntitiesWithoutWordsDrawByTheVariantWithoutThem) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();
		auto& words = Render::EntityUser::instance();

		constexpr uint32_t kMesh = (1u << 21) + 41;
		MaterialComponent material;
		const auto plain = spawn(kMesh, material);
		const auto worded = spawn(kMesh, material);
		Render::EntityUser::Words its{};
		its[0] = 7;
		its[Render::EntityUser::kKind] = 9;
		words.set(worded, its);
		ecss::EntityId own = ecss::INVALID_ID;
		const Finally takeOut([plain, worded, &own] {
			ECSHandler::destroyEntity(plain);
			ECSHandler::destroyEntity(worded);
			if (own != ecss::INVALID_ID) {
				ECSHandler::destroyEntity(own);
			}
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the two were not drawn in two groups";
		bool wordedGroup = false;
		bool plainGroup = false;
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount != 0 && group.vertexShader == ComponentsModule::DefaultGBufferVS
				&& group.fragmentShader == ComponentsModule::DefaultGBufferSolidFS) {
				EXPECT_TRUE(group.words == 0 || group.words == 9) << "drawn for words of a kind nobody has: " << group.words;
				(group.words != 0 ? wordedGroup : plainGroup) = true;
			}
		}
		EXPECT_TRUE(wordedGroup) << "no group that reads words";
		EXPECT_TRUE(plainGroup) << "no group without them";

		words.clear(worded);
		for (int frame = 0; frame < 300 && scene.batchesOfMesh(GpuScene::List::GBuffer, kMesh) != 1; ++frame) {
			step();
		}
		EXPECT_EQ(scene.batchesOfMesh(GpuScene::List::GBuffer, kMesh), 1u) << "its words gone, it was not drawn with the other";

		material.vertexShader = "shaders/own.vs";
		own = spawn(kMesh, material);
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the one with a vertex shader of its own never reached the scene";
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount != 0 && group.vertexShader == "shaders/own.vs") {
				EXPECT_EQ(group.words, Render::EntityUser::kAnyKind) << "a material's own vertex shader drawn as if it handed on no words";
			}
		}

		// The variant's name: the shader as it is with words of any kind, their kind put after whatever variant it names with
		// one kind's, SFE_NO_WORDS without; SFE_NO_NEAR_FADE after that for what is nowhere near the camera.
		constexpr uint32_t kAny = Render::EntityUser::kAnyKind;
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", kAny, true), "shaders/x.fs");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", 0, true), "shaders/x.fs?SFE_NO_WORDS");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", 9, true), "shaders/x.fs?SFE_WORDS_KIND=9");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs?SFE_ROUND=1", 0, true), "shaders/x.fs?SFE_ROUND=1&SFE_NO_WORDS");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", kAny, false), "shaders/x.fs?SFE_NO_NEAR_FADE");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", 9, false), "shaders/x.fs?SFE_WORDS_KIND=9&SFE_NO_NEAR_FADE");
		EXPECT_EQ(GpuScene::fragmentVariant("shaders/x.fs", 0, false), "shaders/x.fs?SFE_NO_WORDS&SFE_NO_NEAR_FADE");
		EXPECT_EQ(GpuScene::fragmentVariant("", 0, false), "");
		EXPECT_TRUE(scene.validate());
	}

	// The near fade's discard (sfe.glsl) is drawn only for what comes near the camera: an entity whose box the camera is in
	// is drawn by a group with it, one 100 m away by a group without, and one with no box, which nothing can say is far, by
	// a group with it. The far one brought to the camera is drawn with it from then on: where an entity stands is followed
	// as its box moves (AABB_UPDATED, GpuScene::markBounds).
	TEST(EngineTest, OnlyWhatIsNearTheCameraKeepsTheNearFade) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();
		const Math::Vec3 camera = renderSystem->getRenderData().mCameraPos;

		constexpr uint32_t kMesh = (1u << 21) + 43;
		MaterialComponent material;
		auto& registry = ECSHandler::registry();
		const auto placed = [&](const Math::Vec3& at) {
			const auto id = spawn(kMesh, material);
			registry.addComponent<ComponentsModule::AABBComponent>(id)->defaultAabbs = {
				FrustumModule::AABB(Math::Vec3{ -0.2f }, Math::Vec3{ 0.2f })
			};
			auto transform = registry.pinComponent<TransformComponent>(id);
			transform->setPos(at);
			transform->markDirty();
			return id;
		};
		const auto near = placed(camera);
		const auto far = placed(camera + Math::Vec3{ 100.f, 0.f, 0.f });
		const auto unplaced = spawn(kMesh, material);
		const Finally takeOut([near, far, unplaced] {
			ECSHandler::destroyEntity(near);
			ECSHandler::destroyEntity(far);
			ECSHandler::destroyEntity(unplaced);
			step();
		});

		// 1 every group of the entity's fades, 0 none, -1 not drawn yet or both.
		const auto fades = [&scene](const ecss::EntityId entity) {
			const auto groups = scene.groupsOf(GpuScene::List::GBuffer, entity);
			int with = 0;
			for (const auto group : groups) {
				with += scene.groups(GpuScene::List::GBuffer)[group].nearFade ? 1 : 0;
			}
			return groups.empty() ? -1 : with == static_cast<int>(groups.size()) ? 1 : with == 0 ? 0 : -1;
		};
		const auto settled = [&] { return fades(near) == 1 && fades(far) == 0 && fades(unplaced) == 1; };
		for (int frame = 0; frame < 300 && !settled(); ++frame) {
			step();
		}
		EXPECT_EQ(fades(near), 1) << "the entity the camera stands in was drawn without the near fade";
		EXPECT_EQ(fades(far), 0) << "the entity 100 m away was drawn with the near fade";
		EXPECT_EQ(fades(unplaced), 1) << "the entity with no box was drawn without the near fade";

		{
			auto transform = registry.pinComponent<TransformComponent>(far);
			transform->setPos(camera);
			transform->markDirty();
		}
		for (int frame = 0; frame < 300 && fades(far) != 1; ++frame) {
			step();
		}
		EXPECT_EQ(fades(far), 1) << "the entity brought to the camera was still drawn without the near fade";
		EXPECT_TRUE(scene.validate());
	}

	// A displaced relief is a draw group of its own, tessellated: two entities alike but for it are drawn in two groups,
	// only the displaced one's tessellated; and a relief that writes its depth is drawn by the relief's own shaders.
	TEST(EngineTest, ADisplacedReliefDrawsTessellatedInAGroupOfItsOwn) {
		auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
		ASSERT_NE(renderSystem, nullptr);
		const auto& scene = renderSystem->scene();

		constexpr uint32_t kMesh = (1u << 21) + 29;
		MaterialComponent material;
		const auto plain = spawn(kMesh, material);
		material.relief.depth = 0.05f;
		material.relief.displace = true;
		material.relief.depthOffset = true;
		const auto displaced = spawn(kMesh, material);
		const Finally takeOut([plain, displaced] {
			ECSHandler::destroyEntity(plain);
			ECSHandler::destroyEntity(displaced);
			step();
		});
		ASSERT_EQ(stepUntil(kMesh, 2), 2u) << "the two were not drawn in two groups";

		bool tessellated = false;
		bool flat = false;
		for (const auto& group : scene.groups(GpuScene::List::GBuffer)) {
			if (group.batchCount == 0 || group.vertexShader != ComponentsModule::DefaultGBufferVS) {
				continue;
			}
			if (group.tessellated) {
				tessellated = true;
				EXPECT_EQ(group.fragmentShader, ComponentsModule::DefaultGBufferReliefSolidFS);
			}
			else if (group.fragmentShader == ComponentsModule::DefaultGBufferSolidFS) {
				flat = true;
			}
		}
		EXPECT_TRUE(tessellated) << "no tessellated group";
		EXPECT_TRUE(flat) << "no plain group";
		// And it casts the shadow of its relief: a caster group of its own, tessellated too.
		bool tessellatedCaster = false;
		bool flatCaster = false;
		for (const auto& group : scene.groups(GpuScene::List::Shadow)) {
			if (group.batchCount != 0) {
				(group.tessellated ? tessellatedCaster : flatCaster) = true;
			}
		}
		EXPECT_TRUE(tessellatedCaster) << "no tessellated caster group";
		EXPECT_TRUE(flatCaster) << "no plain caster group";
		EXPECT_TRUE(scene.validate());
	}
}
