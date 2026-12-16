#include <array>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

#include <json/value.h>

#include "EngineTestFixture.h"
#include "propertiesModule/SceneComponents.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/EnvironmentComponent.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/Hierarchy.h"
#include "propertiesModule/PropertiesSystem.h"
#include "renderModule/Particles.h"
#include "renderModule/renderPasses/SkyCoverPass.h"
#include "rhi/RhiSwitch.h"
#include "rhi/NullRHI.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/OcTreeSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "renderModule/renderPasses/CascadedShadowPass.h"
// Last: it brings <windows.h>, whose near/far macros no header after it may meet.
#include "renderModule/renderPasses/GeometryPass.h"

// The renderer's features (PassEntry::on): a pass exists while its setting is on or the scene has what it draws, and
// going it lets go of everything it made. Counted on the None backend by kind (NullRHI::live). The engine is one for
// every test and the particles let go are the process's, so what is asserted holds in any order the tests run in.
namespace SFE::EngineTests {
	using Render::NullRHI;

	namespace {
		using Counts = std::array<size_t, static_cast<size_t>(NullRHI::Kind::Count)>;

		// What the RHI holds now, by kind.
		Counts live() {
			Counts counts{};
			auto* rhi = dynamic_cast<NullRHI*>(static_cast<Render::RhiSwitch*>(Engine::instance()->rhi())->device());
			EXPECT_NE(rhi, nullptr) << "the tests' engine is not on the None backend";
			for (size_t kind = 0; rhi && kind < counts.size(); ++kind) {
				counts[kind] = rhi->live(static_cast<NullRHI::Kind>(kind));
			}
			return counts;
		}

		size_t total(const Counts& counts) {
			return std::accumulate(counts.begin(), counts.end(), size_t{ 0 });
		}

		std::string said(const Counts& counts) {
			std::string text;
			for (const auto count : counts) {
				text += (text.empty() ? "" : " ") + std::to_string(count);
			}
			return text;
		}

		SystemsModule::RenderSystem& renderer() {
			return *ECSHandler::getSystem<SystemsModule::RenderSystem>();
		}

		// What `cycle` leaves once what stays the engine's (a texture loaded through TextureHandler, the sky's lookup
		// ring of three) has been made: the cycle run until it leaves what it left the time before, at most five times.
		Counts settled(const std::function<Counts()>& cycle) {
			auto after = cycle();
			for (int i = 0; i < 5; ++i) {
				const auto again = cycle();
				if (again == after) {
					break;
				}
				after = again;
			}
			return after;
		}

		// An entity of the world with a sky alone.
		ecss::EntityId sky() {
			auto& registry = ECSHandler::registry();
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id);
			registry.addComponent<ComponentsModule::EnvironmentComponent>(id);
			return id;
		}

		// A scene file of a root with a sky, as a game's scene has them, loaded: its root.
		ecss::EntityId loadSky() {
			Json::Value file;
			file["id"] = "sky scene";
			file["Properties"]["EnvironmentComponent"]["elevation"] = 40.f;
			const auto path = std::filesystem::temp_directory_path() / "sfe_feature_passes_sky.json";
			{
				std::ofstream out(path);
				out << file.toStyledString();
			}
			const auto root = PropertiesModule::PropertiesSystem::loadScene(path.string());
			std::filesystem::remove(path);
			return root;
		}

		void takeOutScene(const ecss::EntityId root) {
			if (root == ecss::INVALID_ID) {
				return;
			}
			auto made = Hierarchy::descendants(root);
			made.insert(made.begin(), root);
			if (auto* octree = ECSHandler::getSystem<SystemsModule::OcTreeSystem>()) {
				octree->detach(made);
			}
			ECSHandler::destroyEntities(made);
		}

		const std::vector<std::string> kSky = { "Environment", "Media" };
	}

	// With nothing in the world to draw and the settings as they are, no pass of the scene's features exists, nor
	// ContactGI and DoF, which are off; the core and the particles' own two always. The list is all there, and the frames
	// go on.
	TEST(FeaturePasses, NoDataNoPass) {
		auto& renderSystem = renderer();
		const int frames = renderSystem.renderedFrames();
		step(3);
		EXPECT_EQ(renderSystem.renderedFrames(), frames + 3);
		for (const char* name : { "Transparent", "Environment", "ParticleSprites", "ParticleClearLiquid" }) {
			EXPECT_FALSE(renderSystem.passOn(name)) << name << " exists with nothing to draw";
		}
		// The engine's own sky cover takes none of the sky: no map is drawn.
		EXPECT_EQ(Render::RenderPasses::SkyCoverPass::strength(), 0.f);
		EXPECT_FALSE(renderSystem.passOn("SkyCover"));
		const auto& graphics = renderSystem.getRenderData().graphics;
		EXPECT_EQ(renderSystem.passOn("Media"), graphics.volumetric);
		const std::pair<const char*, bool> settings[] = { { "SSAO", graphics.ssao }, { "SSS", graphics.sss },
			{ "ContactGI", graphics.contactGi }, { "SSR", graphics.ssr }, { "VolumeLight", graphics.volumetric },
			{ "TAA", graphics.taa }, { "DoF", graphics.dof } };
		for (const auto& [name, on] : settings) {
			EXPECT_EQ(renderSystem.passOn(name), on) << name;
		}
		EXPECT_FALSE(graphics.contactGi);
		EXPECT_FALSE(graphics.dof);
		for (const char* name : { "Particles", "ParticleLiquid", "AnimationCompute", "CascadedShadow", "PointLight", "Geometry", "Scatter", "GroundShade", "SceneDepth", "SunShadow",
			"Lighting", "Final", "GUI", "Debug", "ImGui" }) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " does not exist";
		}
		EXPECT_EQ(renderSystem.renderPassNames(), Render::defaultPasses().names());
	}

	// A sky makes its passes on the next frame, in their places; gone, they go,
	// everything they made with them: a second time round leaves the RHI as the first left it.
	TEST(FeaturePasses, SkyActivatesAndReleasesItsPasses) {
		auto& renderSystem = renderer();
		auto& option = renderSystem.graphicsSettings().volumetric;
		const bool saved = option;
		const Finally restore([&] { option = saved; step(2); });
		option = false;
		ecss::EntityId skyScene = ecss::INVALID_ID;
		const Finally takeOut([&] {
			if (skyScene != ecss::INVALID_ID) {
				ECSHandler::destroyEntity(skyScene);
			}
			step(3);
		});
		std::vector<bool> madeOn;
		const auto cycle = [&] {
			skyScene = sky();
			step(1);
			for (const auto& name : kSky) {
				madeOn.push_back(renderSystem.passOn(name));
			}
			ECSHandler::destroyEntity(skyScene);
			skyScene = ecss::INVALID_ID;
			step(3);
			for (const auto& name : kSky) {
				EXPECT_FALSE(renderSystem.passOn(name)) << name << " outlived the sky";
			}
			return live();
		};
		const auto before = settled(cycle);
		madeOn.clear();
		const auto after = cycle();
		EXPECT_EQ(after, before) << "a sky made and taken away left behind (by kind): " << said(after) << " against "
			<< said(before);
		ASSERT_EQ(madeOn.size(), kSky.size());
		for (size_t i = 0; i < kSky.size(); ++i) {
			EXPECT_TRUE(madeOn[i]) << kSky[i] << " was not made by a sky";
		}
		const auto names = renderSystem.renderPassNames();
		EXPECT_EQ(names, Render::defaultPasses().names()) << "a pass made later is not in its place";
	}

	// The same through a scene loaded, and its entities destroyed.
	TEST(FeaturePasses, LoadedSkyActivatesAndReleasesItsPasses) {
		auto& renderSystem = renderer();
		auto& option = renderSystem.graphicsSettings().volumetric;
		const bool saved = option;
		const Finally restore([&] { option = saved; step(2); });
		option = false;
		ecss::EntityId root = ecss::INVALID_ID;
		const Finally takeOut([&] {
			takeOutScene(root);
			step(3);
		});
		root = loadSky();
		ASSERT_NE(root, ecss::INVALID_ID) << "the scene did not load";
		step(1);
		for (const auto& name : kSky) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " was not made by the scene loaded";
		}
		takeOutScene(root);
		root = ecss::INVALID_ID;
		step(3);
		for (const auto& name : kSky) {
			EXPECT_FALSE(renderSystem.passOn(name)) << name << " outlived the scene";
		}
	}

	TEST(EnvironmentFields, VectorFieldProjectsToTheHorizontalPlane) {
		ComponentsModule::VectorFieldComponent field{ { 0.f, 3.f, 4.f }, 10.f };
		EXPECT_FLOAT_EQ(field.value().y, 6.f);
		EXPECT_FLOAT_EQ(field.horizontal().y, 8.f);
		field.direction = { 0.f, 0.f, 0.f };
		EXPECT_EQ(field.value(), Math::Vec3{});
	}

	TEST(EnvironmentFields, AmbientTransmissionUsesTheDarkestActiveVolume) {
		Render::AmbientVolumes volumes;
		const Math::Vec3 point{};
		EXPECT_FLOAT_EQ(volumes.transmission(point), 1.f);
		Render::AmbientVolume volume;
		for (auto& plane : volume.planes) {
			plane = { 0.f, 0.f, 0.f, 1.f };
		}
		for (float pass : { 0.9f, 0.2f, 0.7f, 0.3f }) {
			volume.attenuation.x = pass;
			EXPECT_TRUE(volumes.add(volume));
		}
		EXPECT_FALSE(volumes.add(volume));
		EXPECT_FLOAT_EQ(volumes.transmission(point), 0.2f);
	}

	TEST(FeaturePasses, LocalMediumWorksWithoutSkyOrShadowGrid) {
		auto& system = renderer();
		auto& option = system.graphicsSettings().volumetric;
		const bool saved = option;
		auto& registry = ECSHandler::registry();
		const auto id = registry.takeEntity();
		const Finally remove([&] {
			ECSHandler::destroyEntity(id);
			option = saved;
			step(2);
		});
		option = false;
		registry.addComponent<TransformComponent>(id, id);
		using Medium = ComponentsModule::MediumComponent;
		using Serializer = PropertiesModule::ComponentSerializer<Medium>;
		Json::Value fields;
		fields["radius"] = 15.f;
		fields["inner_radius"] = 5.f;
		fields["absorption"] = 0.25f;
		fields["anisotropy"] = -0.2f;
		Serializer::load(id, fields);
		bool found = false;
		for (const auto& [entity, medium] : registry.view<const Medium>()) {
			if (entity == id && medium) {
				found = true;
				Json::Value savedFields;
				Serializer::save(*medium, savedFields);
				for (const auto& key : fields.getMemberNames()) {
					EXPECT_EQ(savedFields[key], fields[key]) << key;
				}
			}
		}
		ASSERT_TRUE(found);
		step(2);
		EXPECT_TRUE(system.passOn("Media"));
		EXPECT_FALSE(system.passOn("Environment"));
		EXPECT_FALSE(system.passOn("VolumeLight"));
		for (const auto& [entity, medium] : registry.view<Medium>()) {
			if (entity == id && medium) {
				medium->density = 0.f;
			}
		}
		step(2);
		EXPECT_FALSE(system.passOn("Media"));
	}

	// Transmission is a mesh material, including in a world without a sky.
	TEST(FeaturePasses, TransmissionUsesTheTransparentListWithoutSky) {
		auto& registry = ECSHandler::registry();
		auto& system = renderer();
		const auto id = registry.takeEntity();
		const Finally remove([&] {
			ECSHandler::destroyEntity(id);
			step(2);
		});
		registry.addComponent<TransformComponent>(id, id);
		registry.addComponent<MeshComponent>(id)->meshGraph.root().value = { (1u << 21) + 42, 0, 0, 3, 3 };
		auto material = registry.addComponent<ComponentsModule::MaterialComponent>(id);
		material->transparent = true;
		material->castsShadow = false;
		material->fragmentShader = "shaders/transmission.fs";
		material->ior = 1.333f;
		SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
		const auto list = Render::GpuScene::List::Transparent;
		for (int n = 0; n < 300 && !system.scene().instances(list); ++n) {
			step();
		}
		step(1);
		ASSERT_GT(system.scene().instances(list), 0u);
		EXPECT_TRUE(system.passOn("Transparent"));
		EXPECT_FALSE(system.passOn("Environment"));
		bool found = false;
		for (const auto& group : system.scene().groups(list)) {
			found |= group.fragmentShader == "shaders/transmission.fs";
		}
		EXPECT_TRUE(found);
	}

	// Glass in the scene makes the glass pass on the next frame, its pipelines as it draws; the last glass gone, the
	// pass goes, and all it made with it.
	TEST(FeaturePasses, GlassGoesWithTheLastOfIt) {
		auto& renderSystem = renderer();
		const auto& scene = renderSystem.scene();
		ecss::EntityId glass = ecss::INVALID_ID;
		const Finally takeOut([&] {
			if (glass != ecss::INVALID_ID) {
				ECSHandler::destroyEntity(glass);
			}
			step(2);
		});
		constexpr uint32_t kMesh = (1u << 21) + 41;
		const auto spawnGlass = [&] {
			auto& registry = ECSHandler::registry();
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id);
			registry.addComponent<MeshComponent>(id)->meshGraph.root().value = { kMesh, 0, 0, 3, 3 };
			ComponentsModule::MaterialComponent material;
			material.transparent = true;
			*registry.addComponent<ComponentsModule::MaterialComponent>(id) = material;
			SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
			return id;
		};
		bool drawn = true;
		const auto cycle = [&] {
			glass = spawnGlass();
			for (int frame = 0; frame < 300 && scene.instances(Render::GpuScene::List::Transparent) == 0; ++frame) {
				step();
			}
			step(1);
			drawn = drawn && scene.instances(Render::GpuScene::List::Transparent) > 0 && renderSystem.passOn("Transparent");
			ECSHandler::destroyEntity(glass);
			glass = ecss::INVALID_ID;
			step(2);
			EXPECT_EQ(scene.instances(Render::GpuScene::List::Transparent), 0u);
			EXPECT_FALSE(renderSystem.passOn("Transparent")) << "the glass pass outlived the last glass";
			return live();
		};
		const auto before = settled(cycle);
		const auto after = cycle();
		EXPECT_TRUE(drawn) << "glass in the scene did not make the glass pass";
		EXPECT_EQ(after, before) << "glass made and taken away left behind (by kind): " << said(after) << " against " << said(before);
	}

	// Every pass of the engine's list lets go of all it made, the features that come and go and the passes always there
	// alike -- all of them are let go of when the device is made anew (Render::DeviceLife, RenderSystem): a copy
	// of each, switched on and off by the test, holds more while it exists, and its second time round leaves the RHI by
	// kind as its first did. A raw handle left in any of them shows here.
	TEST(FeaturePasses, EveryPassLetsGoOfAllItMade) {
		auto& renderSystem = renderer();
		std::vector<std::string> added;
		const Finally remove([&] {
			for (const auto& name : added) {
				renderSystem.removeRenderPass(name);
			}
			step(1);
		});
		size_t features = 0;
		for (const auto& entry : Render::defaultPasses().entries()) {
			// An anchor kept in the list and never made has nothing to let go of.
			if (!entry.enabled) {
				continue;
			}
			if (entry.on) {
				++features;
			}
			bool on = false;
			Render::PassEntry copy{ "Test" + entry.name, entry.make };
			copy.on = [&on](const SystemsModule::RenderData&) { return on; };
			ASSERT_TRUE(renderSystem.addRenderPass(std::move(copy), entry.name)) << entry.name;
			added.push_back("Test" + entry.name);
			EXPECT_FALSE(renderSystem.passOn(added.back()));
			Counts whileOn{};
			const auto cycle = [&] {
				on = true;
				step(2);
				whileOn = live();
				EXPECT_TRUE(renderSystem.passOn(added.back())) << entry.name << " was not made";
				on = false;
				step(2);
				EXPECT_FALSE(renderSystem.passOn(added.back())) << entry.name << " was not let go of";
				return live();
			};
			const auto before = settled(cycle);
			const auto after = cycle();
			if (entry.on) {
				EXPECT_GT(total(whileOn), total(before)) << entry.name << " held nothing while it existed";
			}
			EXPECT_EQ(after, before) << entry.name << " left behind (by kind): " << said(after) << " against " << said(before);
			renderSystem.removeRenderPass(added.back());
			added.pop_back();
		}
		EXPECT_EQ(features, 15u);
	}

	// The particles' pass and the liquid's are there before anything is let go, made with the renderer: the frame that
	// first takes a burst or a drop makes nothing. The motes' and the clear liquid's come with a sky. None goes when what
	// was let go has gone: what comes and goes with play does not make and destroy a pass with every burst.
	TEST(FeaturePasses, ParticlesFindTheirPassesMade) {
		auto& renderSystem = renderer();
		ecss::EntityId heaven = ecss::INVALID_ID;
		const Finally takeOut([&] {
			if (heaven != ecss::INVALID_ID) {
				ECSHandler::destroyEntity(heaven);
			}
			step(2);
		});
		using Render::Particles::Burst;
		using Render::Particles::Look;
		EXPECT_TRUE(renderSystem.passOn("Particles")) << "the particles' pass waits for a particle to be made";
		EXPECT_TRUE(renderSystem.passOn("ParticleLiquid")) << "the liquid's pass waits for a drop to be made";
		EXPECT_FALSE(renderSystem.passOn("ParticleSprites")) << "the motes' pass was made with no sky";
		heaven = sky();
		step(1);
		EXPECT_TRUE(renderSystem.passOn("ParticleSprites")) << "the motes' pass was not made with a sky";
		EXPECT_TRUE(renderSystem.passOn("ParticleClearLiquid")) << "the clear liquid's pass was not made with a sky";

		// The first burst and the first drop make nothing: the passes there run, and the frames go on.
		const int frames = renderSystem.renderedFrames();
		Render::Particles::emit(Burst{ .look = Look::Chip, .count = 8, .life = 0.2f });
		Render::Particles::emit(Burst{ .look = Look::Drop, .count = 8, .life = 0.2f });
		step(2);
		EXPECT_EQ(renderSystem.renderedFrames(), frames + 2);
		for (const char* name : { "Particles", "ParticleSprites", "ParticleLiquid", "ParticleClearLiquid" }) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name;
		}

		step(90);
		EXPECT_FALSE(Render::Particles::alive(Engine::instance()->animationClock())) << "what was let go lives on";
		for (const char* name : { "Particles", "ParticleSprites", "ParticleLiquid", "ParticleClearLiquid" }) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " went when what it draws had gone";
		}
		ECSHandler::destroyEntity(heaven);
		heaven = ecss::INVALID_ID;
		step(1);
		EXPECT_FALSE(renderSystem.passOn("ParticleSprites"));
		EXPECT_FALSE(renderSystem.passOn("ParticleClearLiquid"));
		EXPECT_TRUE(renderSystem.passOn("Particles"));
		EXPECT_TRUE(renderSystem.passOn("ParticleLiquid"));
	}

	// The passes the renderer makes as it is made itself -- before it is among the systems, where ECSHandler::getSystem
	// finds none -- still draw the scene's voxels: the G-buffer's and the sun's maps take the scene from the render data.
	// Made without it, the far copies the scene's tree lists as voxels and cells were drawn by nothing.
	TEST(ScenePasses, ThePassesMadeWithTheRendererDrawTheScenesVoxels) {
		auto& renderSystem = renderer();
		EXPECT_EQ(renderSystem.getRenderData().scene, &renderSystem.scene());
		bool geometry = false;
		bool sun = false;
		for (const auto& pass : renderSystem.renderPasses()) {
			if (const auto* g = dynamic_cast<const Render::RenderPasses::GeometryPass*>(pass.get())) {
				geometry = true;
				EXPECT_TRUE(static_cast<bool>(g->mVoxelPipeline)) << "the G-buffer draws no voxels";
			}
			if (const auto* c = dynamic_cast<const Render::RenderPasses::CascadedShadowPass*>(pass.get())) {
				sun = true;
				EXPECT_TRUE(c->drawsVoxels()) << "the sun's maps take no voxels";
			}
		}
		EXPECT_TRUE(geometry) << "no G-buffer pass made";
		EXPECT_TRUE(sun) << "no sun's shadow pass made";
	}
}
