#include <array>
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <string>
#include <vector>

#include <json/value.h>

#include "EngineTestFixture.h"
#include "mathModule/Angles.h"
#include "propertiesModule/SceneComponents.h"
#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "renderModule/Environment.h"
#include "renderModule/IblBaker.h"
#include "renderModule/Media.h"
#include "systemsModule/Fields.h"
#include "componentsModule/TransformComponent.h"
#include "componentsModule/Hierarchy.h"
#include "propertiesModule/PropertiesSystem.h"
#include "renderModule/Particles.h"
#include "renderModule/renderPasses/SkyCoverPass.h"
#include "rhi/RhiSwitch.h"
#include "rhi/NullRHI.h"
#include "systemsModule/TasksManager.h"
#include "systemsModule/systems/RenderSystem.h"
#include "renderModule/renderPasses/ParticlePass.h"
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

		// An environment of the colour of its direction's height, as an application gives one.
		void giveEnvironment(const float brightness = 1.f) {
			Render::Environment::set([brightness](const Math::Vec3& dir) {
				const float up = dir.y * 0.5f + 0.5f;
				return Math::Vec3{ 0.2f + 0.3f * up, 0.3f + 0.3f * up, 0.5f + 0.4f * up } * brightness;
			});
		}

		// An entity of the world with a medium alone: a layer of mist over its plane.
		ecss::EntityId medium() {
			auto& registry = ECSHandler::registry();
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id);
			auto mist = registry.addComponent<ComponentsModule::MediumComponent>(id);
			mist->scaleHeight = 4.f;
			mist->scattering = 0.02f;
			return id;
		}

		// A scene file of a root with a medium, as an application's scene has them, loaded: its root.
		ecss::EntityId loadMedium() {
			Json::Value file;
			file["id"] = "medium scene";
			file["Properties"]["TransformComponent"]["Pos"].append(0.f);
			file["Properties"]["TransformComponent"]["Pos"].append(0.f);
			file["Properties"]["TransformComponent"]["Pos"].append(0.f);
			file["Properties"]["MediumComponent"]["shape"] = "layer";
			file["Properties"]["MediumComponent"]["scale_height"] = 4.f;
			file["Properties"]["MediumComponent"]["scattering"] = 0.02f;
			const auto path = std::filesystem::temp_directory_path() / "sfe_feature_passes_medium.json";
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
			ECSHandler::destroyEntities(made);
		}

		// The passes an environment and a medium make.
		const std::vector<std::string> kEnvironmentPasses = { "Environment", "Media" };
	}

	// With nothing in the world to draw and the settings as they are, no pass of the scene's features exists, nor
	// ContactGI and DoF, which are off; the core and the particles' own two always. The list is all there, and the frames
	// go on.
	TEST(FeaturePasses, NoDataNoPass) {
		auto& renderSystem = renderer();
		const int frames = renderSystem.renderedFrames();
		step(3);
		EXPECT_EQ(renderSystem.renderedFrames(), frames + 3);
		for (const char* name : { "Transparent", "Environment" }) {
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
		for (const char* name : { "Particles", "ParticleLiquid", "ParticleSprites", "ParticleClearLiquid", "AnimationCompute", "CascadedShadow", "Geometry", "Scatter", "GroundShade", "SceneDepth", "ShadowMaps", "PointLight", "SunShadow",
			"Lighting", "Final", "GUI", "Debug", "ImGui" }) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " does not exist";
		}
		EXPECT_EQ(renderSystem.renderPassNames(), Render::defaultPasses().names());
	}

	// An environment and a medium make their passes on the next frame, in their places; gone, they go, everything they
	// made with them: a second time round leaves the RHI as the first left it.
	TEST(FeaturePasses, AnEnvironmentAndAMediumActivateAndReleaseTheirPasses) {
		auto& renderSystem = renderer();
		auto& option = renderSystem.graphicsSettings().volumetric;
		const bool saved = option;
		const Finally restore([&] { option = saved; step(2); });
		option = false;
		ecss::EntityId mist = ecss::INVALID_ID;
		const Finally takeOut([&] {
			if (mist != ecss::INVALID_ID) {
				ECSHandler::destroyEntity(mist);
			}
			Render::Environment::clear();
			step(3);
		});
		std::vector<bool> madeOn;
		const auto cycle = [&] {
			giveEnvironment();
			mist = medium();
			step(1);
			for (const auto& name : kEnvironmentPasses) {
				madeOn.push_back(renderSystem.passOn(name));
			}
			ECSHandler::destroyEntity(mist);
			mist = ecss::INVALID_ID;
			Render::Environment::clear();
			step(3);
			for (const auto& name : kEnvironmentPasses) {
				EXPECT_FALSE(renderSystem.passOn(name)) << name << " outlived what made it";
			}
			return live();
		};
		const auto before = settled(cycle);
		madeOn.clear();
		const auto after = cycle();
		EXPECT_EQ(after, before) << "an environment and a medium made and taken away left behind (by kind): " << said(after)
			<< " against " << said(before);
		ASSERT_EQ(madeOn.size(), kEnvironmentPasses.size());
		for (size_t i = 0; i < kEnvironmentPasses.size(); ++i) {
			EXPECT_TRUE(madeOn[i]) << kEnvironmentPasses[i] << " was not made";
		}
		const auto names = renderSystem.renderPassNames();
		EXPECT_EQ(names, Render::defaultPasses().names()) << "a pass made later is not in its place";
	}

	// A medium through a scene loaded makes its pass, and its entities destroyed, the pass goes; an environment is not a
	// scene's and none is made.
	TEST(FeaturePasses, ALoadedMediumActivatesAndReleasesItsPass) {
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
		root = loadMedium();
		ASSERT_NE(root, ecss::INVALID_ID) << "the scene did not load";
		step(1);
		EXPECT_TRUE(renderSystem.passOn("Media")) << "the medium's pass was not made by the scene loaded";
		EXPECT_FALSE(renderSystem.passOn("Environment")) << "a scene made an environment";
		takeOutScene(root);
		root = ecss::INVALID_ID;
		step(3);
		EXPECT_FALSE(renderSystem.passOn("Media")) << "the medium's pass outlived the scene";
	}

	// Fields of a role add up at a point: a uniform one the same everywhere, a radial one towards its origin and falling
	// off with the distance as it asks; the up is against the gravity, +Y with none, and the level wind the wind across it.
	TEST(EnvironmentFields, FieldsAddUpAtAPoint) {
		auto& registry = ECSHandler::registry();
		using Field = ComponentsModule::FieldComponent;
		std::vector<ecss::EntityId> made;
		const Finally remove([&] { ECSHandler::destroyEntities(made); });
		const auto field = [&](const Field& value, const Math::Vec3& at) {
			const auto id = registry.takeEntity();
			registry.addComponent<TransformComponent>(id, id)->setPos(at);
			*registry.addComponent<Field>(id) = value;
			made.push_back(id);
		};
		const Math::Vec3 point{ 3.f, 4.f, 0.f };
		EXPECT_EQ(Fields::up(point), (Math::Vec3{ 0.f, 1.f, 0.f })) << "no gravity is not a +Y up";
		EXPECT_FALSE(Fields::any(Field::Role::Gravity));

		// A planet's pull at its centre: 10 at 5 metres out, as the square of the distance.
		field({ .role = Field::Role::Gravity, .shape = Field::Shape::Radial, .strength = 10.f, .reference = 5.f, .falloff = 2.f }, {});
		const auto pull = Fields::at(Field::Role::Gravity, point);
		EXPECT_NEAR(pull.x, -6.f, 1e-4f);
		EXPECT_NEAR(pull.y, -8.f, 1e-4f);
		const auto up = Fields::up(point);
		EXPECT_NEAR(up.x, 0.6f, 1e-5f);
		EXPECT_NEAR(up.y, 0.8f, 1e-5f);
		const auto farther = Fields::at(Field::Role::Gravity, point * 2.f);
		EXPECT_NEAR(Math::length(farther), 2.5f, 1e-4f) << "not as the square of the distance";

		// Two winds add up; what blows along the up is no part of the level wind.
		field({ .role = Field::Role::Wind, .direction = { 0.f, 0.f, 2.f }, .strength = 0.3f }, {});
		field({ .role = Field::Role::Wind, .direction = up, .strength = 0.4f }, {});
		const auto wind = Fields::at(Field::Role::Wind, point);
		EXPECT_NEAR(Math::length(wind), 0.5f, 1e-5f);
		const auto level = Fields::levelWind(point);
		EXPECT_NEAR(level.strength, 0.3f, 1e-5f);
		EXPECT_NEAR(level.direction.z, 1.f, 1e-5f);
		EXPECT_EQ(Fields::at(Field::Role::Gravity, point), pull) << "a wind added to the gravity";
	}

	// The environment's map folds every direction onto the square and back, and a bake reads back what was given.
	TEST(EnvironmentFields, TheEnvironmentMapHoldsEveryDirection) {
		for (const Math::Vec3 dir : { Math::Vec3{ 0.f, 1.f, 0.f }, Math::Vec3{ 0.f, -1.f, 0.f }, Math::Vec3{ 1.f, 0.f, 0.f },
			Math::Vec3{ -0.3f, -0.8f, 0.52f }, Math::Vec3{ 0.6f, 0.2f, -0.77f } }) {
			const auto unit = Math::normalize(dir);
			const auto back = Render::Environment::dirOf(Render::Environment::uvOf(unit));
			EXPECT_NEAR(Math::dot(back, unit), 1.f, 1e-5f) << dir.x << " " << dir.y << " " << dir.z;
		}
		const Finally clear([] { Render::Environment::clear(); });
		Render::Environment::set([](const Math::Vec3& dir) { return Math::Vec3{ dir.y > 0.f ? 1.f : 0.f, 0.5f, 0.f }; });
		const auto baked = Render::Environment::baked();
		ASSERT_TRUE(baked) << "the first environment was not baked at once";
		EXPECT_NEAR(baked->sample({ 0.f, 1.f, 0.f }).x, 1.f, 1e-5f);
		EXPECT_NEAR(baked->sample({ 0.f, -1.f, 0.f }).x, 0.f, 1e-5f);
		EXPECT_NEAR(baked->mean.y, 0.5f, 1e-4f);
		EXPECT_NEAR(baked->upperMean.x, 1.f, 0.02f);
		EXPECT_NEAR(baked->mean.x, 0.5f, 0.02f);
	}

	// As fine as it was asked for, another size on the device as well, and the reflections' cube with it.
	TEST(EnvironmentFields, TheMapsAreAsFineAsAsked) {
		const Finally clear([] { Render::Environment::clear(); });
		Render::Environment::clear();
		// A stripe of light a degree wide: told from its surroundings by a fine map alone.
		const auto stripe = [](const Math::Vec3& dir) { return Math::Vec3{ std::fabs(dir.x) < 0.0087f ? 1.f : 0.f }; };
		Render::Environment::set(stripe, 1024);
		const auto fine = Render::Environment::baked();
		ASSERT_TRUE(fine);
		EXPECT_EQ(fine->size, 1024u);
		EXPECT_NEAR(fine->sample({ 0.f, 0.f, -1.f }).x, 1.f, 0.01f);
		EXPECT_NEAR(fine->sample(Math::normalize(Math::Vec3{ 0.03f, 0.f, -1.f })).x, 0.f, 0.01f);
		EXPECT_EQ(Render::computeIbl(fine.get(), 1.f).size, 512);
		Render::Environment::clear();
		Render::Environment::set(stripe);
		EXPECT_EQ(Render::Environment::baked()->size, Render::Environment::kSize);
		EXPECT_EQ(Render::computeIbl(Render::Environment::baked().get(), 1.f).size, 64);
	}

	// A few texels far brighter than the rest are spread over what a rough surface mirrors: every texel of a rough level
	// is near its neighbours, none a spark. An even light comes through every level as it was.
	// A white wall under an even sky is as bright as the sky: neither brighter nor darker than what it stands before.
	TEST(EnvironmentFields, AMatteSurfaceIsAsBrightAsAnEvenSky) {
		Render::Environment::set([](const Math::Vec3&) { return Math::Vec3{ 0.5f, 0.7f, 0.9f }; });
		const auto lit = Render::computeIbl(Render::Environment::baked().get(), 1.f);
		const auto twice = Render::computeIbl(Render::Environment::baked().get(), 1.f, 2.f);
		Render::Environment::clear();
		for (size_t i = 0; i < lit.irradiance.size(); i += 4) {
			ASSERT_NEAR(lit.irradiance[i], 0.5f, 0.005f);
			ASSERT_NEAR(lit.irradiance[i + 1], 0.7f, 0.005f);
			ASSERT_NEAR(lit.irradiance[i + 2], 0.9f, 0.005f);
			ASSERT_NEAR(twice.irradiance[i], 1.f, 0.01f);
		}
	}

	// The environment's room reaches the frame's shaders, and goes from them as it is taken back.
	TEST(FeaturePasses, TheEnvironmentsRoomIsTheFrames) {
		const Finally clear([] { Render::Environment::setRoom(std::nullopt); });
		const auto& frame = renderer().getRenderData().current;
		step(1);
		EXPECT_EQ(frame.roomEye.w, 0.f);
		Render::Environment::setRoom(Render::Environment::Room{ { 1.f, 2.f, 3.f }, { -4.f, 0.f, -5.f }, { 6.f, 7.f, 8.f } });
		step(1);
		EXPECT_EQ(frame.roomEye.w, 1.f);
		EXPECT_EQ(frame.roomEye.z, 3.f);
		EXPECT_EQ(frame.roomLow.x, -4.f);
		EXPECT_EQ(frame.roomHigh.y, 7.f);
		Render::Environment::setRoom(std::nullopt);
		step(1);
		EXPECT_EQ(frame.roomEye.w, 0.f);
	}

	TEST(EnvironmentFields, RoughReflectionsHaveNoSparks) {
		const Finally clear([] { Render::Environment::clear(); });
		Render::Environment::clear();
		Render::Environment::set([](const Math::Vec3& dir) {
			return Math::Vec3{ Math::dot(dir, Math::normalize(Math::Vec3{ 0.4f, 0.5f, -0.7f })) > 0.9999f ? 5000.f : 1.f };
		}, 512);
		const auto lit = Render::computeIbl(Render::Environment::baked().get(), 1.f);
		for (size_t mip = 2; mip < lit.prefilter.size(); ++mip) {
			const auto& level = lit.prefilter[mip];
			const size_t side = static_cast<size_t>(lit.size) >> mip;
			for (size_t face = 0; face < 6; ++face) {
				for (size_t y = 0; y < side; ++y) {
					for (size_t x = 0; x + 1 < side; ++x) {
						const size_t i = ((face * side + y) * side + x) * 4;
						const float a = level[i], b = level[i + 4];
						ASSERT_LT((std::max)(a, b), 2.5f * (std::min)(a, b) + 1.f) << "level " << mip << ", face " << face << ", " << x << " " << y;
					}
				}
			}
		}
		Render::Environment::clear();
		Render::Environment::set([](const Math::Vec3&) { return Math::Vec3{ 0.5f }; });
		for (const auto& level : Render::computeIbl(Render::Environment::baked().get(), 2.f).prefilter) {
			for (size_t i = 0; i < level.size(); i += 4) {
				ASSERT_NEAR(level[i], 1.f, 1e-3f);
			}
		}
	}

	// A photograph's sun is a light of its own, where it stands and as bright as it was; the picture keeps the rest.
	TEST(EnvironmentFields, APhotographGivesItsSunApart) {
		constexpr int kWidth = 256, kHeight = 128;
		// An even sky of 0.5 with a sun of 2 x 2 texels at the right of the middle, up; RGBE, each texel 4 bytes.
		std::string file = "#?RADIANCE\nFORMAT=32-bit_rle_rgbe\n\n-Y 128 +X 256\n";
		for (int y = 0; y < kHeight; ++y) {
			for (int x = 0; x < kWidth; ++x) {
				const bool sun = (x == 191 || x == 192) && (y == 31 || y == 32);
				const unsigned char texel[4] = { 128, 128, 128, static_cast<unsigned char>(sun ? 128 + 13 : 128) }; // 4096, 0.5
				file.append(reinterpret_cast<const char*>(texel), 4);
			}
		}
		const auto path = std::filesystem::temp_directory_path() / "sfe_photograph.hdr";
		std::ofstream(path, std::ios::binary) << file;
		const Finally gone([path] { std::error_code error; std::filesystem::remove(path, error); });

		const auto photograph = Render::Environment::photograph(path.string());
		ASSERT_TRUE(photograph);
		EXPECT_EQ(photograph->size, 256u);
		// A quarter round to the right of straight ahead (-Z), half way up.
		const auto expected = Math::normalize(Math::Vec3{ 1.f, 1.f, 0.f });
		EXPECT_GT(Math::dot(photograph->toSun, expected), 0.9998f);
		const float solidAngle = 4.f * (2.f * Math::kPi / kWidth) * (Math::kPi / kHeight) * std::sin(Math::kPi * 0.25f);
		EXPECT_NEAR(photograph->sun.x, 4096.f * solidAngle / Math::kPi, 0.05f * 4096.f * solidAngle / Math::kPi);
		EXPECT_NEAR(photograph->radiance({ 0.f, 0.f, -1.f }).x, 0.5f, 0.01f);
		EXPECT_LT(photograph->radiance(expected).x, 400.f);
		EXPECT_GT(photograph->radiance(expected).x, 5.f);

		// Turned a quarter to the right the same sun is behind.
		const auto turned = Render::Environment::photograph(path.string(), 90.f);
		ASSERT_TRUE(turned);
		EXPECT_GT(Math::dot(turned->toSun, Math::normalize(Math::Vec3{ 0.f, 1.f, 1.f })), 0.9998f);
		EXPECT_NEAR(turned->radiance(turned->toSun).x, photograph->radiance(photograph->toSun).x, 0.1f * photograph->radiance(photograph->toSun).x);
		EXPECT_FALSE(Render::Environment::photograph("no/such/sky.hdr"));
	}

	TEST(EnvironmentFields, AmbientTransmissionUsesTheDarkestActiveVolume) {
		Render::AmbientVolumes volumes;
		const Math::Vec3 point{};
		EXPECT_FLOAT_EQ(volumes.transmission(point), 1.f);
		Render::SfeAmbientVolume volume{};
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
		fields["shape"] = "shell";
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
		// What the air and the shafts of light in it are both worked out from.
		EXPECT_TRUE(Render::Media::any());
		const auto media = Render::Media::gather();
		ASSERT_EQ(media.size(), 1u);
		EXPECT_FLOAT_EQ(media[0].originRadius.w, 15.f);
		EXPECT_FLOAT_EQ(media[0].optical.x, 5.f);
		EXPECT_FLOAT_EQ(media[0].optical.w, 0.25f) << "its absorption times its density";
		step(2);
		EXPECT_TRUE(system.passOn("Media"));
		EXPECT_FALSE(system.passOn("Environment"));
		EXPECT_FALSE(system.passOn("VolumeLight"));
		for (const auto& [entity, medium] : registry.view<Medium>()) {
			if (entity == id && medium) {
				medium->density = 0.f;
			}
		}
		EXPECT_FALSE(Render::Media::any());
		EXPECT_TRUE(Render::Media::gather().empty()) << "air with nothing in it";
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

	// A body of glass has its group bend what is behind it, drawn or not by the walls it is sorted among; a wall alone bends nothing.
	TEST(FeaturePasses, ABodyOfGlassBendsWhatIsBehindIt) {
		auto& registry = ECSHandler::registry();
		auto& scene = renderer().scene();
		const auto list = Render::GpuScene::List::Transparent;
		const auto bends = [&] {
			bool any = false;
			for (const auto& group : scene.groups(list)) {
				any |= group.bends;
				EXPECT_TRUE(!group.bends || group.fragmentShader == ComponentsModule::DefaultGlassFS) << group.fragmentShader;
			}
			return any;
		};
		std::vector<ecss::EntityId> made;
		const Finally remove([&] {
			for (const auto id : made) {
				ECSHandler::destroyEntity(id);
			}
			step(2);
		});
		const bool before = bends();
		const auto spawn = [&](const float thickness) {
			const auto was = scene.instances(list);
			const auto id = registry.takeEntity();
			made.push_back(id);
			registry.addComponent<TransformComponent>(id, id);
			registry.addComponent<MeshComponent>(id)->meshGraph.root().value = { (1u << 21) + 43, 0, 0, 3, 3 };
			ComponentsModule::MaterialComponent material;
			material.transparent = true;
			material.transmission = 1.f;
			material.thickness = thickness;
			*registry.addComponent<ComponentsModule::MaterialComponent>(id) = material;
			SystemsModule::TasksManager::instance()->notify({ id, SystemsModule::MESH_UPDATED });
			for (int n = 0; n < 300 && scene.instances(list) == was; ++n) {
				step();
			}
			step(1);
			EXPECT_GT(scene.instances(list), was);
		};
		spawn(0.f);
		EXPECT_EQ(bends(), before) << "a wall of glass bends";
		spawn(0.05f);
		EXPECT_TRUE(bends());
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
		const auto passes = Render::defaultPasses();
		for (const auto& entry : passes.entries()) {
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
		EXPECT_EQ(features, 13u);
	}

	// A field of specks (rain, dust in the air) is drawn from the frame it is given, with no particle let go before it:
	// the pass drawing it runs, and has the particles' buffer it binds. It stops with the field.
	TEST(FeaturePasses, AFieldIsDrawnBeforeAnyParticleIsLetGo) {
		namespace P = Render::Particles;
		ASSERT_EQ(P::emitted(), 0u) << "a test before this one let a particle go: it tries nothing then";
		auto& renderSystem = renderer();
		const auto passes = Render::defaultPasses();
		const auto runs = [&](const std::string& name) {
			const auto& entries = passes.entries();
			const auto found = std::find_if(entries.begin(), entries.end(), [&](const Render::PassEntry& entry) { return entry.name == name; });
			return found != entries.end() && found->runs && found->runs(renderSystem.getRenderData());
		};
		step(1);
		EXPECT_FALSE(runs("Particles"));
		EXPECT_FALSE(runs("ParticleSprites")) << "nothing to show, and it runs";

		P::field(1, P::Field{ .kind = 1, .count = 5 });
		const Finally clear([] { P::field(1, {}); });
		EXPECT_TRUE(runs("Particles"));
		EXPECT_TRUE(runs("ParticleSprites")) << "the field waits for a particle";
		EXPECT_FALSE(runs("ParticleLiquid")) << "a field is no drop";
		step(1);
		EXPECT_TRUE(static_cast<bool>(renderSystem.getRenderData().frame.buffer(Render::FrameId::ParticleBuffer)))
			<< "the pass drawing the field has no buffer to bind";

		P::field(1, {});
		EXPECT_FALSE(runs("ParticleSprites"));
	}

	// The particles' passes are there before anything is let go, made with the renderer: the frame that first takes a
	// burst or a drop makes nothing. None goes when what was let go has gone: what comes and goes with play does not make
	// and destroy a pass with every burst.
	TEST(FeaturePasses, ParticlesFindTheirPassesMade) {
		auto& renderSystem = renderer();
		using Render::Particles::Burst;
		using Render::Particles::Look;
		const char* kParticlePasses[] = { "Particles", "ParticleSprites", "ParticleLiquid", "ParticleClearLiquid" };
		for (const char* name : kParticlePasses) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " waits for a particle to be made";
		}

		// The first burst and the first drop make nothing: the passes there run, and the frames go on.
		const int frames = renderSystem.renderedFrames();
		Render::Particles::emit(Burst{ .look = Look::Chip, .count = 8, .life = 0.2f });
		Render::Particles::emit(Burst{ .look = Look::Drop, .count = 8, .life = 0.2f });
		step(2);
		EXPECT_EQ(renderSystem.renderedFrames(), frames + 2);
		for (const char* name : kParticlePasses) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name;
		}

		step(90);
		EXPECT_FALSE(Render::Particles::alive(Engine::instance()->animationClock())) << "what was let go lives on";
		for (const char* name : kParticlePasses) {
			EXPECT_TRUE(renderSystem.passOn(name)) << name << " went when what it draws had gone";
		}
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
