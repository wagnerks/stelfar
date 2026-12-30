#include "RenderSystem.h"
#include "renderModule/WhileUsed.h"
#include "renderModule/PerFrame.h"
#include "renderModule/Utils.h"
#include "rhi/RhiSwitch.h"

#include <set>
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>

#include "core/Clocks.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/PoseBoxes.h"
#include "renderModule/Environment.h"
#include "systemsModule/Fields.h"
#include "renderModule/EntityUser.h"
#include "renderModule/Limbs.h"
#include "renderModule/MaterialRounds.h"
#include "renderModule/FrameCapture.h"
#include "renderModule/RenderResources.h"
#include "renderModule/TerrainPatch.h"
#include "renderModule/UserFrameSet.h"
#include "renderModule/Decals.h"
#include "renderModule/DeviceThread.h"

#include "CameraSystem.h"
#include "systemsModule/SystemManager.h"
#include "renderModule/PassList.h"
#include "core/EngineConfig.h"
#include "componentsModule/ArmatureComponent.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/IsDrawableComponent.h"
#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/ModelComponent.h"
#include "componentsModule/OutlineComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "core/Pending.h"
#include "debugModule/Benchmark.h"
#include "debugModule/Profiler.h"
#include "ecss/Registry.h"
#include "logsModule/logger.h"
#include "renderModule/Utils.h"
#include "renderModule/renderPasses/CascadedShadowPass.h"
#include "renderModule/renderPasses/LightingPass.h"
#include "renderModule/renderPasses/SSAOPass.h"
#include "renderModule/renderPasses/DebugPass.h"
#include "renderModule/renderPasses/PointLightPass.h"
#include "propertiesModule/SceneEvents.h"
#include "runtimeBridge/RuntimeBridge.h"

#include "componentsModule/TransformComponent.h"
#include "renderModule/TextRenderer.h"
#include "renderModule/renderPasses/GUIPass.h"

#include "componentsModule/MaterialComponent.h"
#include "componentsModule/MeshComponent.h"
#include "componentsModule/ArmatureComponent.h"
#include "renderModule/renderPasses/GeometryPass.h"
#include "renderModule/renderPasses/AnimationComputePass.h"
#include "containersModule/Vector.h"

namespace SFE::SystemsModule {

	namespace {
		// Writes one PNG per pass output plus a crc index, so a comparison script can find the
		// FIRST pass where two backends diverge instead of guessing from the final image.
		class PassDumpWriter {
		public:
			explicit PassDumpWriter(std::string dir) : mDir(std::move(dir)) {
				if (mDir.empty()) {
					return;
				}
				std::error_code ec;
				std::filesystem::create_directories(mDir, ec);
				mIndex.open(std::filesystem::path(mDir) / "passes.csv", std::ios::trunc);
				if (mIndex) {
					mIndex << "index,pass,slot,width,height,crc\n";
				}
			}

			// Stage 0: what every slot holds before any pass has run. Written, so a comparison always has a
			// baseline for a slot that one backend changes in a pass and the other leaves as it was.
			void seed(const Render::FrameBlackboard& frame) {
				if (mDir.empty()) {
					return;
				}
				dumpAll(0, "seed", frame);
			}

			void write(size_t passIndex, const char* passName, const Render::FrameBlackboard& frame) {
				if (mDir.empty()) {
					return;
				}
				dumpAll(passIndex + 1, passName, frame);
			}

		private:
			// Every texture on the blackboard, so each intermediate stage is compared, not a hand-picked
			// few. dump() skips a slot whose content has not changed, so a pass only reports what it wrote.
			void dumpAll(size_t passIndex, const char* passName, const Render::FrameBlackboard& frame) {
				for (const auto& name : frame.textureNames()) {
					const auto tex = frame.texture(name.c_str());
					if (name == Render::FrameId::ShadowCsmDepth) {
						// A depth array: the RHI cannot report its layer count, the cascades' frame can.
						const auto* csm = frame.data<Render::CsmFrame>(Render::FrameId::Csm);
						const auto cascades = csm ? static_cast<uint32_t>(csm->shadowCascades.size()) : 0u;
						for (uint32_t cascade = 0; cascade < cascades; ++cascade) {
							dump(passIndex, passName, name + ".cascade" + std::to_string(cascade), tex, cascade);
						}
						continue;
					}
					dump(passIndex, passName, name, tex);
				}
			}

			void dump(size_t passIndex, const char* passName, const std::string& slot, Render::TextureHandle tex, uint32_t layer = 0) {
				auto* rhi = Engine::instance()->rhi();
				if (!tex || !rhi) {
					return;
				}
				std::vector<uint8_t> rgba;
				int width = 0;
				int height = 0;
				if (!rhi->readbackTexture(tex, rgba, width, height, layer)) {
					return;
				}

				// A slot a pass did not change is not written again; the comparison carries the last dump forward.
				const uint32_t crc = Render::crcOfPixels(rgba);
				auto& last = mLastCrc[slot];
				if (last == crc) {
					return;
				}
				last = crc;

				char name[160];
				std::snprintf(name, sizeof(name), "%02d_%s_%s.png", static_cast<int>(passIndex), passName, slot.c_str());
				const auto path = (std::filesystem::path(mDir) / name).string();
				if (Render::writePng(path, rgba, width, height) && mIndex) {
					mIndex << passIndex << ',' << passName << ',' << slot << ','
						<< width << ',' << height << ',' << crc << '\n';
					mIndex.flush();
				}
			}

			std::string mDir;
			std::ofstream mIndex;
			std::unordered_map<std::string, uint32_t> mLastCrc;
		};

		// The graphics settings as numbers to tune (Params), bound to the ones this system draws with: those tuned before
		// under the keys they had, the rest in "Graphics" under their label in the Graphics panel, with its range for the
		// drag.
		void registerGraphics(GraphicsSettings& gfx) {
			constexpr const char* kGraphics = "Graphics";
			Params::bind(kGraphics, "ssao", gfx.ssao, { .help = "The ambient occlusion's pass (SSAOPass) on or off." });
			Params::bind(kGraphics, "ssr", gfx.ssr, { .help = "The screen-space reflections' pass (SSRPass) on or off." });
			Params::bind(kGraphics, "volumetric", gfx.volumetric, { .help = "The light in the air (VolumeLightPass) on or off." });
			Params::bind(kGraphics, "taa", gfx.taa, { .help = "The temporal anti-aliasing (TAAPass) on or off; --no-taa holds "
				"it off for the run." });
			Params::bind(kGraphics, "dof", gfx.dof, { .help = "The depth of field (DoFPass) on or off." });
			Params::bind(kGraphics, "bloom", gfx.bloom, { .help = "The bloom (FinalPass) on or off." });
			Params::bind(kGraphics, "sheen", gfx.sheen, { .help = "The soft sheen on rough dielectrics on or off." });
			Params::bind(kGraphics, "sss", gfx.sss, { .help = "The light spread under the skin (SSSPass) on or off." });
			Params::bind(kGraphics, "contact gi", gfx.contactGi, { .help = "The contact GI (ContactGIPass) on or off." });

			Params::bind(kGraphics, "ssr distance", gfx.ssrDistance, { .min = 2.f, .max = 80.f });
			Params::bind(kGraphics, "vol density", gfx.volumetricDensity, { .help = "How many times as thick the air is to "
				"the sun's shafts of light as the scene's media are (MediumComponent: haze, mist, fog): 1 as thick, 0 no shafts.",
				.min = 0.f, .max = 8.f });
			Params::bind(kGraphics, "vol intensity", gfx.volumetricIntensity, { .min = 0.f, .max = 8.f });
			Params::bind(kGraphics, "vol anisotropy", gfx.volumetricAnisotropy, { .min = -0.9f, .max = 0.9f });
			Params::bind(kGraphics, "vol distance", gfx.volumetricDistance, { .min = 10.f, .max = 200.f });
			Params::bind(kGraphics, "history blend", gfx.taaBlend, { .help = "TAA's history weight. Must stay high enough "
				"that the jitter pattern averages out over its 8 phases: at 0.72 the resolve settles in ~3.6 frames and the "
				"pattern shows as shimmer.", .min = 0.5f, .max = 0.99f });
			Params::bind(kGraphics, "dof focus", gfx.dofFocus, { .min = 1.f, .max = 80.f });
			Params::bind(kGraphics, "dof range", gfx.dofRange, { .min = 1.f, .max = 80.f });
			Params::bind(kGraphics, "dof blur", gfx.dofBlur, { .min = 0.f, .max = 16.f });

			// Its own name: the Graphics panel has the bloom's pass and its strength both under "bloom".
			Params::bind(kGraphics, "bloom strength", gfx.bloomStrength, { .min = 0.f, .max = 2.f });
			Params::bind(kGraphics, "exposure", gfx.exposure, { .min = 0.2f, .max = 2.5f });
			Params::bind(kGraphics, "ca", gfx.chromaticAberration, { .help = "Chromatic aberration.", .min = 0.f, .max = 0.012f });
			Params::bind(kGraphics, "sharpness", gfx.sharpness, { .help = "Contrast adaptive sharpening after the tonemap: 0 "
				"leaves the image as TAA resolved it, 1 is as far as the filter goes before it starts ringing.", .min = 0.f,
				.max = 1.f });
			Params::bind(kGraphics, "auto exposure", gfx.autoExposure, { .help = "The eye following the scene's brightness: "
				"exposure then only nudges it." });
			Params::bind(kGraphics, "adaptation speed", gfx.adaptationSpeed, { .help = "How fast the eye follows the scene's "
				"brightness, per second.", .min = 0.1f, .max = 8.f });
			Params::bind(kGraphics, "lens flare", gfx.flareStrength, { .min = 0.f, .max = 2.f });
			Params::bind(kGraphics, "warmth", gfx.warmth, { .help = "The grade: -1 cool .. 1 warm.", .min = -1.f, .max = 1.f });
			Params::bind(kGraphics, "saturation", gfx.saturation, { .help = "The grade's saturation, around 1.", .min = 0.f,
				.max = 2.f });
			Params::bind(kGraphics, "contrast", gfx.contrast, { .help = "The grade's contrast, around 1.", .min = 0.5f,
				.max = 1.5f });

			Params::bind(kGraphics, "view distance", gfx.viewDistance, { .help = "Metres the camera sees at most: its far "
				"plane. Past it the scene fades into the haze, and nothing further out is drawn at all.", .min = 100.f,
				.max = 5000.f });
			Params::bind(kGraphics, "glass roughness", gfx.glassRoughness, { .min = 0.04f, .max = 0.6f });

			// Skin: the sun scattered under it and through it, and the sheen's soft light and rim on what the application
			// says takes it (sfeUserLitSurface).
			Params::bind("Skin", "sheen", gfx.sheenStrength, { .min = 0.f, .max = 3.f });
			Params::bind("Skin", "rim", gfx.rimStrength, { .min = 0.f, .max = 2.f });
			Params::bind("Skin", "scatter wrap", gfx.sssWrap, { .min = 0.f, .max = 3.f });
			Params::bind("Skin", "scatter", gfx.sssStrength, { .min = 0.f, .max = 2.5f });
			Params::bind("Skin", "scatter radius", gfx.sssRadius, { .help = "Metres a tap of the light spread under the skin "
				"(sss.fs), the red reaching three taps.", .min = 0.0005f, .max = 0.01f });
			Params::bind(kGraphics, "contact", gfx.contactStrength, { .min = 0.f, .max = 2.f });
			Params::bind(kGraphics, "contact dist", gfx.contactDistance, { .min = 0.2f, .max = 4.f });
			Params::bind(kGraphics, "contact thick", gfx.contactThickness, { .min = 0.01f, .max = 0.5f });
			Params::bind(kGraphics, "gi", gfx.giStrength, { .min = 0.f, .max = 2.f });
			Params::bind(kGraphics, "gi radius", gfx.giRadius, { .min = 0.1f, .max = 2.5f });

			Params::bind(kGraphics, "sun intensity", gfx.sunIntensity, { .min = 0.f, .max = 8.f });
			Params::bind("Light", "sky", gfx.iblStrength, { .help = "The sky's light against the sun's.", .min = 0.f,
				.max = 2.f });
			Params::bind("Light", "shadow fill", gfx.shadowAmbient, { .help = "How much of the sky's light is left in the "
				"sun's shade and on a side turned from the sun.", .min = 0.f, .max = 1.f });
			Params::bind("AO", "radius", gfx.ssaoRadius, { .help = "Metres round a point the ambient occlusion (ssao.cs, "
				"horizon based) looks for what covers it." });
			Params::bind("AO", "thickness", gfx.ssaoThickness, { .help = "Metres thick the ambient occlusion takes what "
				"stands in front to be." });
			Params::bind("AO", "intensity", gfx.ssaoIntensity, { .help = "The power the ambient occlusion's visibility is "
				"raised to." });
			Params::bind("AO", "sun share", gfx.ssaoSun, { .help = "The share of the ambient occlusion the sun's light takes "
				"as well (painted: a crease is dark in the sun too)." });
			Params::bind("AO", "thin floor", gfx.ssaoThinFloor, { .help = "The least of the ambient occlusion a "
				"thin sheet that light comes through keeps (a leaf, a blade of grass)." });
			Params::bind("Shadows", "sun width", gfx.shadowSunWidth, { .help = "The sun's width, as the penumbra's metres a "
				"metre from the caster: the shadow is sharp where it leaves what casts it, wider the further it falls." });
			Params::bind("Shadows", "penumbra most", gfx.shadowPenumbraMost, { .help = "The widest penumbra of the sun's "
				"shadow, metres." });
			Params::bind("Shadows", "slope bias", gfx.shadowSlopeBias, { .help = "The casters' depth pushed off the sun by "
				"this many times their own depth's change across a texel (CascadedShadowPass), so a coarse mesh does not "
				"shadow itself in facets along the edge the light leaves." });
			Params::bind("Shadows", "slope bias most", gfx.shadowSlopeBiasMost, { .help = "The most the casters' depth is "
				"pushed off the sun by the slope bias, metres." });
			Params::bind("Shadows", "thin light", gfx.shadowThinLight, { .help = "The share of the sun thin sheets, a tree's "
				"leaves, let through to what lies under them (sfeLightHole)." });
			Params::bind("Shadows", "refresh rate", gfx.shadowRefreshRate, { .help = "How many times a second each cascade "
				"of the sun's shadow is drawn anew at most, 0 every frame (CascadedShadowPass)." });

			Params::bind("Render", "lod pixels", gfx.lodPixels, { .help = "The fewest pixels the eye sees change, on a "
				"screen 1080 lines high whatever the frame's resolution and render scale (sfeLodPixelsPerUnit): a coarser level "
				"of a model is drawn once what it changes shows as less. A change counts whole where it is a fiftieth of the thing "
				"it is made to or more, less for less (noticedError), so one number does for a lamp and a hill: smaller keeps "
				"the detail further. The camera's; the shadows' is Shadows/lod pixels.", .min = 0.25f, .max = 8.f });
			Params::bind("Render", "lod lost pixels", gfx.lodLostPixels, { .help = "The widest a piece of a model (a twig, a "
				"leaf card) may look, in the pixels of Render/lod pixels, for a coarser level that has none of it left to be "
				"drawn: smaller keeps thin branches further. The camera's; the shadows' is Shadows/lod lost pixels.",
				.min = 0.05f, .max = 8.f });
			Params::bind("Terrain", "coarser past", gfx.terrainLodDistance, { .help = "Metres from the eye to a chunk of "
				"the ground past which it is drawn a level coarser (about half its triangles)." });
			Params::bind("Geometry", "cut-out prepass", gfx.cutoutPrepass, { .help = "What is cut out by its alpha (leaves, "
				"a fence) drawn for its depth alone before it is shaded, so each pixel of it is shaded once (GeometryPass): 1 "
				"on, 0 off." });

			Params::bind(kGraphics, "sun rays", gfx.sunRays, { .help = "Shafts of light from the sun through the gaps in "
				"the clouds and the trees, gathered over the bloom pass.", .min = 0.f, .max = 3.f });
		}

		// `names` after `heading`, comma separated: "none" for none.
		std::string listed(const char* heading, const std::vector<std::string>& names) {
			std::string line = heading;
			for (size_t i = 0; i < names.size(); ++i) {
				line += (i == 0 ? "" : ", ") + names[i];
			}
			if (names.empty()) {
				line += "none";
			}
			return line;
		}

		// The passes in draw order, then those of them that do not exist on the first frame (PassEntry::on), for one start
		// to be put beside another's: to the log, and to load_times.log beside the executable, after the systems' order
		// (SystemManager.cpp).
		void writePassOrder(const std::vector<std::string>& names, const std::vector<std::string>& off) {
			const auto order = listed("passes, in order: ", names);
			const auto absent = listed("passes off: ", off);
			LogsModule::Logger::LOG_INFO("%s", order.c_str());
			LogsModule::Logger::LOG_INFO("%s", absent.c_str());
			if (FILE* file = std::fopen((FileSystem::executableDir() / "load_times.log").string().c_str(), "a")) {
				std::fputs(order.c_str(), file);
				std::fputs("\n", file);
				std::fputs(absent.c_str(), file);
				std::fputs("\n\n", file);
				std::fclose(file);
			}
		}
	}

	RenderSystem::RenderSystem(Render::PassList passes) : System({ SFE::SystemsModule::TaskType::TRAHSFORM_RELOADED , SFE::SystemsModule::TaskType::ARMATURE_UPDATED, ANIMATION_UPDATED, MATERIAL_UPDATED, MESH_UPDATED, ENTITY_DESTROYED, AABB_UPDATED }),
		mResources(std::make_unique<Render::Resources>()) {
		mRenderData.resources = mResources.get();
		// Before anything reads them: some passes read theirs as they are made, below.
		registerGraphics(mGraphics);
		mRenderData.graphics = mGraphics;
		mGpuCapacity = 4096;
		mBoneCapacity = 4096;

		// What the application asked of its list and could not be had is said first, and loud: a pass left out or put
		// elsewhere draws another picture. Then the entries kept in the list's order, the passes that are to exist made
		// with the rest of its part on the device; the others are made the first frame they are to (settlePasses), the
		// scene being loaded after this.
		mFrameInputs = std::move(passes.frameInputs);
		for (const auto& error : passes.errors()) {
			LogsModule::Logger::LOG_FATAL(false, "RenderSystem: the pass list was not built as asked: %s", error.c_str());
		}
		for (const auto& entry : passes.entries()) {
			if (entry.enabled) {
				placeEntry(entry, mPassEntries.size());
			}
		}
		makeOnDevice();
		mEverythingUp = false; // nothing yet: what is in the world already is taken up below and on the first frame
		mDeviceLife = Render::DeviceLife::Membership("renderer", Render::DeviceLife::Layer::Systems, [this] { letGoOfDevice(); },
			[this] { makeOnDevice(); });

		// What is in the world already -- a scene loaded before this ctor -- never reached us through ARMATURE_UPDATED
		// or ANIMATION_UPDATED, so its bones and clips are taken up here. Transforms are refreshed on the first frame,
		// and GpuScene starts dirty.
		auto& live = ECSHandler::registry();
		for (auto id : live.getAllEntities()) {
			if (live.hasComponent<ComponentsModule::ArmatureBonesComponent>(id)) {
				markGpuDirty(mGpuDirtyBones, id);
			}
			if (live.hasComponent<ComponentsModule::AnimationComponent>(id)) {
				markGpuDirty(mDirtyAnimations, id);
			}
		}
	}


	void RenderSystem::makeOnDevice() {
		auto* rhi = Engine::instance()->rhi();
		// As many frames in flight as this device has.
		mGpuFrames = Render::frameSlots();
		mCameraUbo.assign(mGpuFrames, {});
		mCameraUboPost.assign(mGpuFrames, {});
		mFrameSet.assign(mGpuFrames, {});
		{
			Render::DescriptorSetLayoutDesc frameLayout;
			frameLayout.bindings = {
				// The tessellation's too: a displaced relief's (DefaultGBufferReliefTCS/TES) reads the matrices and its material.
				{ 5, Render::DescriptorType::UniformBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment | Render::ShaderStage::Geometry
					| Render::ShaderStage::TessControl | Render::ShaderStage::TessEval },
				// The pixel's too: a cell's voxel is put back in the space of the copy it was made of (voxel.fs).
				{ 1, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment },
				{ 2, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Compute },
				{ 3, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment },
				// What moved, where it stood the frame before (MovedTransforms, sfe_model_before.glsl).
				{ 8, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex },
				{ 70, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex },
				{ 9, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Compute },
				// Vertex too: the G-buffer vertex shader reads how a material sways in the wind.
				{ 7, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment
					| Render::ShaderStage::TessControl | Render::ShaderStage::TessEval },
				// The heights under the ground drawn dense near the camera (TerrainPatch): its producer's, or a texel of 0.
				{ 35, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Vertex },
				// And how far each of its vertices is moved sideways: its producer's, or a texel of none.
				{ 36, Render::DescriptorType::CombinedImageSampler, Render::ShaderStage::Vertex },
				// Each entity's words (EntityUser): eight an entity, an application's for its shaders. Fragment too: the
				// scene's voxels read those of the copy each is of (voxel.fs).
				{ 37, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex | Render::ShaderStage::Fragment },
				// Every plant's limbs (Limbs), what of it sways in the wind about where it hangs.
				{ 38, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Vertex },
				// Which pixels each round of a material drawn in rounds leaves the next (GeometryPass, sfe_rounds.glsl).
				{ Render::Rounds::kLeftBinding, Render::DescriptorType::StorageBuffer, Render::ShaderStage::Fragment },
			};
			// A clustered group's vertices, pulled (MeshVaoRegistry::bindPull).
			MeshVaoRegistry::addPullBindings(frameLayout);
			frameSetLayout = rhi->createDescriptorSetLayout(frameLayout);
			mRenderData.frameSetLayout = frameSetLayout;
		}
		// The channels an application hands the engine's shaders (its frame data, each entity's words, the ground drawn
		// dense), made before any pass is: a pass lays out the user frame set in its init.
		Render::Decals::instance().declareFrame();
		Render::UserFrameSet::instance().create(*rhi, mGpuFrames);
		Render::EntityUser::instance().create(*rhi);
		Render::Limbs::instance().create(*rhi);
		Render::createTerrainPatch(*rhi);

		createSceneBuffers(mGpuCapacity);
		makeBoneBuffers(mBoneCapacity);
		// The scene's and all the passes' shaders and pipelines side by side.
		rhi->makeTogether([this] {
			mScene.init();
			mRenderData.scene = &mScene;
			for (uint32_t slot = 0; slot < mGpuFrames; ++slot) {
				createGpuFrameResources(slot);
			}
			bindGpuFrame();

			settlePasses(false);
		});
		// Everything the world holds goes up again with the next frame, into what was just made.
		mEverythingUp = true;
	}

	void RenderSystem::letGoOfDevice() {
		waitDeviceFrame();
		auto* rhi = Engine::instance()->rhi();
		// The passes first: what they made of the channels and the targets goes with them, and they unpublish.
		for (size_t i = 0; i < mRenderPasses.size(); ++i) {
			if (mRenderPasses[i]) {
				letGoOf(i);
			}
		}
		targetsChanged();
		mResources = std::make_unique<Render::Resources>();
		mRenderData.resources = mResources.get();
		// The channels' device objects, what the application wrote into them kept.
		Render::Decals::instance().destroy(*rhi);
		Render::UserFrameSet::instance().destroy();
		Render::EntityUser::instance().letGoOfDevice();
		Render::Limbs::instance().letGoOfDevice();
		Render::destroyTerrainPatch();
		mScene.letGoOfDevice();
		mMaterials.letGoOfDevice();
		for (uint32_t slot = 0; slot < mGpuFrames; ++slot) {
			rhi->destroyBuffer(mCameraUbo[slot]);
			rhi->destroyBuffer(mCameraUboPost[slot]);
			if (mFrameSet[slot]) {
				rhi->freeDescriptorSet(mFrameSet[slot]);
			}
			mCameraUbo[slot] = {};
			mCameraUboPost[slot] = {};
			mFrameSet[slot] = {};
		}
		mFrameSetPatchHeights.clear();
		mFrameSetWords.clear();
		mFrameSetMoved.clear();
		mMoved.letGo(*rhi);
		for (auto* buffer : { &transforms, &bones, &prevBones }) {
			rhi->destroyBuffer(*buffer);
			*buffer = {};
		}
		if (frameSetLayout) {
			rhi->destroyDescriptorSetLayout(frameSetLayout);
		}
		frameSetLayout = {};
		mRenderData.frameSetLayout = {};
		// Made at the sizes they have now by makeOnDevice, not by the next upload.
		mUpload.transformCapacity = 0;
		mUpload.boneCapacity = 0;
		bindGpuFrame();
	}

	namespace {
		// The jitter's phases at the render's own size: as many more as the resolve's output has pixels to a render's
		// (TAAPass draws it up), so every output pixel has a sample land near it within one round (8 at 1:1, 32 at 2:1).
		constexpr int kTaaJitterPhases = 8;
		constexpr int kTaaJitterPhasesMost = 64;

		// Radical inverse of `index` in `base`, in [0, 1).
		float halton(int index, int base) {
			float f = 1.f;
			float r = 0.f;
			while (index > 0) {
				f /= static_cast<float>(base);
				r += f * static_cast<float>(index % base);
				index /= base;
			}
			return r;
		}
	}

	void RenderSystem::update(float dt) {
		FUNCTION_BENCHMARK;

		// The frame before off the device's thread first: everything below writes what it reads, and the graphics
		// settings it drew with are this frame's from here.
		waitDeviceFrame();
		mRenderData.graphics = mGraphics;

		// Systems that ran earlier this frame may have queued asynchronous work (AABB) that the
		// culling below reads; a still picture lets it finish so what is drawn does not depend on scheduling.
		if (Clocks::stillPicture()) {
			Tasks::waitIdle();
		}
		// The temporal resolve turned on or off with the render at another size than the window: the passes from it on draw
		// at the other size now (resized on the device, below).
		const bool resized = settlePostSize();
		auto frameLock = tryLockWorldRead();

		// This frame's camera, read before it becomes current: taken after, it was the previous frame's camera drawing
		// this frame's objects, and anything the camera follows shook by however long the last frame took.
		{
			auto playerCamera = ECSHandler::getSystem<CameraSystem>()->getCurrentCamera();
			const auto cameraComp = ECSHandler::registry().pinComponent<const CameraComponent>(playerCamera);
			// The copy the transform worker publishes, not TransformComponent itself: the worker rewrites that
			// matrix while this thread reads it, and a moving camera now and then got a half-written view.
			// Replacing the copy waits for pins, so a pinned copy is whole.
			Math::Mat4 cameraTransform{ 1.f };
			if (const auto copy = ECSHandler::registry().pinComponent<const ComponentsModule::TransformMatComp>(playerCamera)) {
				cameraTransform = copy->mTransform;
			}
			else if (const auto transformComp = ECSHandler::registry().pinComponent<const TransformComponent>(playerCamera)) {
				cameraTransform = transformComp->getTransform(); // before the first reload reached RenderSystem
			}

			mRenderData.nextCameraProjection = cameraComp->getProjection();
			const float viewDistance = (std::max)(mRenderData.graphics.viewDistance, mRenderData.nextCameraProjection.getNear() + 1.f);
			mRenderData.nextCameraProjection.setFar((std::min)(mRenderData.nextCameraProjection.getFar(), viewDistance));
			mRenderData.next.projection = mRenderData.nextCameraProjection.getProjectionsMatrix();
			mRenderData.next.view = inverse(cameraTransform);
			mRenderData.next.PV = mRenderData.next.projection * mRenderData.next.view;

			mRenderData.mNextCameraPos = cameraTransform[3].xyz;
			mRenderData.next.eye = { mRenderData.mNextCameraPos.x, mRenderData.mNextCameraPos.y, mRenderData.mNextCameraPos.z, 1.f };
			const Math::Vec3 forward = -cameraTransform[2];
			mRenderData.mNextViewDir = normalize(forward);
			mRenderData.mNextCamFrustum = FrustumModule::createFrustum(mRenderData.next.PV);
		}

		mRenderData.prevPV = mRenderData.current.PV;
		const auto windBefore = mRenderData.current.wind;
		const auto eyeBefore = mRenderData.current.eye;
		mRenderData.current = mRenderData.next;
		mRenderData.current.eyeBefore = eyeBefore;
		if (const auto room = Render::Environment::room()) {
			mRenderData.current.roomEye = { room->eye.x, room->eye.y, room->eye.z, 1.f };
			mRenderData.current.roomLow = { room->low.x, room->low.y, room->low.z, 0.f };
			mRenderData.current.roomHigh = { room->high.x, room->high.y, room->high.z, 0.f };
		}
		{
			// Wrapped so the float keeps its precision in a long session; the sway jumps once an hour.
			const float seconds = static_cast<float>(std::fmod(Engine::instance()->animationClock(), 3600.0));
			// The wind at the eye along the level there, for the shaders: they take it as blowing across +Y.
			const auto wind = Fields::levelWind(mRenderData.mNextCameraPos);
			const float across = std::hypot(wind.direction.x, wind.direction.z);
			const Math::Vec2 along = across > 1e-6f ? Math::Vec2{ wind.direction.x / across, wind.direction.z / across } : Math::Vec2{ 1.f, 0.f };
			mRenderData.current.wind = { along.x, wind.strength, along.y, seconds };
			// Nothing moved from the last frame when the pictures start again: the clock was set, not run.
			const bool fresh = windBefore.w == 0.f || Clocks::restarting();
			mRenderData.current.windBefore = fresh ? mRenderData.current.wind : windBefore;
		}
		mRenderData.cameraProjection = mRenderData.nextCameraProjection;

		mRenderData.mCameraPos = mRenderData.mNextCameraPos;
		mRenderData.mViewDir = mRenderData.mNextViewDir;
		mRenderData.mCamFrustum = mRenderData.mNextCamFrustum;

		// Counted from the frame the pictures start again, so a still picture lands on the same jitter every run.
		mRenderData.taaFrame = Clocks::restarting() ? 0 : mRenderData.taaFrame + 1;
		mRenderData.taaJitterX = 0.f;
		mRenderData.taaJitterY = 0.f;

		// TAA resolves nothing without a sub-pixel offset per frame: every frame would sample the
		// same points and the history would already equal the current image. Only the matrices the
		// GPU rasterizes with are jittered -- mRenderData.current stays clean, so prevPV, culling
		// and the post-TAA debug overlay keep working in unjittered screen space.
		SfeRenderMatrices gpuMatrices = mRenderData.current;
		// The motion vectors compare these two, so neither carries the jitter the rasterizer uses.
		gpuMatrices.PVNoJitter = mRenderData.current.PV;
		gpuMatrices.prevPVNoJitter = mRenderData.prevPV;
		if (mRenderData.graphics.taa) {
			const auto& screen = Engine::instance()->getWindow()->getScreenData();
			if (screen.renderW > 0 && screen.renderH > 0) {
				const float up = static_cast<float>(screen.postW) * static_cast<float>(screen.postH)
					/ (static_cast<float>(screen.renderW) * static_cast<float>(screen.renderH));
				const int phases = std::clamp(static_cast<int>(std::lround(kTaaJitterPhases * (std::max)(1.f, up))),
					kTaaJitterPhases, kTaaJitterPhasesMost);
				const int phase = mRenderData.taaFrame % phases + 1;
				mRenderData.taaJitterX = halton(phase, 2) - 0.5f;
				mRenderData.taaJitterY = halton(phase, 3) - 0.5f;

				// perspectiveRH_NO gives w = -z_view, so a term on the z column survives the
				// perspective divide as a constant NDC shift, unlike one on the translation column.
				gpuMatrices.projection[2][0] -= 2.f * mRenderData.taaJitterX / static_cast<float>(screen.renderW);
				gpuMatrices.projection[2][1] -= 2.f * mRenderData.taaJitterY / static_cast<float>(screen.renderH);
				gpuMatrices.PV = gpuMatrices.projection * gpuMatrices.view;
			}
		}

		gpuMatrices.invProjection = Math::inverse(gpuMatrices.projection);
		gpuMatrices.invView = Math::inverse(gpuMatrices.view);

		// The frame as the device's thread reads it, the world closed to it (WorldGuard): the window, the clocks, the
		// fields, the environment and the lights.
		Engine::instance()->publishFrame();
		Fields::takeFrame();
		Render::Environment::takeFrame();
		mRenderData.directional = Render::gatherDirectionalLights(mRenderData.graphics.sunIntensity);
		mRenderData.ambient = {};
		mRenderData.exposure = 1.f;
		mRenderData.seen = {};
		for (const auto& gather : mFrameInputs) {
			gather(mRenderData);
		}

		// What changed of the scene, read while the world's read lock holds it.
		if (frameLock) {
			SFE_PROFILE_ZONE("Gather scene");
			gatherScene();
		}

		// Which passes exist this frame, from what the frame then is -- its settings, this frame's jitter among what they
		// decide, and the scene as it was just taken -- made or let go of on the device's thread when that changes any,
		// before any of them gathers.
		if (passesChange()) {
			Render::DeviceThread::run([this] { settlePasses(); }, "Settle passes");
		}

		// What each pass needs of the world and of this thread (RenderPass::gather), the debug UI built among it: the
		// world is closed to the device's thread while it records the frame.
		{
			SFE_PROFILE_ZONE("Gather passes");
			for (size_t i = 0; i < mRenderPasses.size(); ++i) {
				if (shouldRunPass(i)) {
					SFE_PROFILE_ZONE(i < mPassEntries.size() ? mPassEntries[i].name.c_str() : "Pass gather");
					mRenderPasses[i]->gather(mRenderData);
				}
			}
		}
		// Bones grown while the frame's ranges were given (the scene's, the passes'): every pose goes up into the new ones.
		if (mUpload.bonesGrown) {
			mUpload.bonesGrown = false;
			std::vector<ecss::EntityId> ids;
			ids.reserve(mBoneRanges.size());
			for (const auto& [entity, range] : mBoneRanges) {
				ids.push_back(entity);
			}
			std::sort(ids.begin(), ids.end());
			stageBones(ids);
		}

		// The channels as the main thread leaves them, which systems write as they go: the entities' words and the
		// application's frame data, taken for the device's thread to send.
		Render::EntityUser::instance().stage();
		Render::UserFrameSet::instance().stage();

		// The rest on the device's thread (Render::DeviceThread), while this one goes on to the next frame's systems: what
		// the frame reads was taken above, and the next update waits for it before it takes anything again. With the
		// overlap off, waited for here.
		static bool& kOverlap = Params::value("Render", "overlap", true, { .help = "The next frame's systems run on the main "
			"thread while the device's thread records this one (RenderSystem::update); off, the main thread waits for each "
			"frame to be recorded before it goes on." });
		mDeviceFrame = Render::DeviceThread::post([this, resized, gpuMatrices, frame = Pending::now()] {
			// What it records to read back later is stamped with the frame whose world it is (SFE::Pending).
			Pending::recording(frame);
			renderOnDevice(resized, gpuMatrices);
			Pending::recorded(frame);
		}, "Render frame");
		if (!kOverlap) {
			waitDeviceFrame();
		}
	}

	void RenderSystem::waitDeviceFrame() {
		if (!mDeviceFrame.valid()) {
			return;
		}
		SFE_PROFILE_ZONE(Debug::Profiler::kWaitGpu);
		mDeviceFrame.wait();
		mDeviceFrame.reset();
		RenderDebugInfo::takeShown();
	}

	void RenderSystem::renderOnDevice(const bool resized, const SfeRenderMatrices& gpuMatrices) {
		// The world is the next frame's update's from here (WorldGuard): what the frame needs of it was taken above.
		WorldGuard::Scope world;
		auto* rhi = Engine::instance()->rhi();
		// The frame slot was waited for in Engine::update, before the frame's time was taken.
		bindGpuFrame();
		if (resized) {
			resize();
		}
		rhi->updateBuffer(cameraMatricesUBO, 0, sizeof(SfeRenderMatrices), &gpuMatrices);
		{
			SFE_PROFILE_ZONE("Render scene upload");
			uploadScene();
		}
		renderFrame();
	}

	void RenderSystem::gatherScene() {
		if (mEverythingUp) {
			// The device made anew (makeOnDevice): every transform, pose and clip the world holds goes up into what it made,
			// as into buffers grown.
			mEverythingUp = false;
			stageAllTransforms();
			mUpload.bonesGrown = true;
			std::lock_guard lock(mGpuDirtyMutex);
			auto& live = ECSHandler::registry();
			for (auto [id, animation] : live.view<const ComponentsModule::AnimationComponent>()) {
				mDirtyAnimations.push_back(id);
			}
		}
		if (mRefreshTransforms) {
			// A reload that finished before we subscribed -- or while the constructor ran -- never reached
			// notify, so the copies are taken from the source once, now that every later reload does.
			mRefreshTransforms = false;
			auto& live = ECSHandler::registry();
			for (auto [id, matComp, transform] : live.view<ComponentsModule::TransformMatComp, const TransformComponent>()) {
				if (matComp && transform) {
					matComp->mTransform = transform->getTransform();
					markGpuDirty(mGpuDirtyTransforms, id);
				}
			}
		}
		{
			SFE_PROFILE_ZONE("Render dirty");
			std::vector<ecss::EntityId> dirtyTransforms;
			std::vector<ecss::EntityId> dirtyBones;
			std::vector<ecss::EntityId> destroyed;
			{
				std::lock_guard lock(mGpuDirtyMutex);
				dirtyTransforms.swap(mGpuDirtyTransforms);
				dirtyBones.swap(mGpuDirtyBones);
				destroyed.swap(mDestroyedBones);
			}
			// Before the poses are read: a reused id takes a range of its own when it is next asked for.
			for (const auto entity : destroyed) {
				releaseBones(entity);
			}
			for (auto* ids : { &dirtyTransforms, &dirtyBones }) {
				std::sort(ids->begin(), ids->end());
				ids->erase(std::unique(ids->begin(), ids->end()), ids->end());
			}
			if (!dirtyTransforms.empty()) {
				const size_t capacityBefore = mGpuCapacity;
				ensureGpuCapacity(dirtyTransforms.back());
				if (mGpuCapacity == capacityBefore) {
					stageTransforms(dirtyTransforms); // otherwise the grow already took everything live
				}
			}
			stageBones(dirtyBones);
		}
		{
			SFE_PROFILE_ZONE("Render scene");
			// An entity whose words came, went or are of another kind is drawn by another variant of its shaders now
			// (GpuScene::fragmentVariant).
			for (const auto entity : Render::EntityUser::instance().takeKindChanges()) {
				mScene.markEntity(entity);
			}
			mScene.update(mMaterials);
			// The placed copies' poses: the room of those taken away given back, those given or changed sent up with this
			// frame, as their instances are.
			for (const auto id : mScene.unposed()) {
				releaseBones(id);
			}
			stageBones(mScene.posed());
		}
		SFE_PROFILE_ZONE("Render added");
		// An entity can join the scene after this frame's dirty transforms were taken, its id past the
		// buffer; the grow takes every live transform, its own included.
		ensureGpuCapacity(mScene.maxEntity());
		// The dirty transforms were taken before the scene read its pending entities, and a transform the worker
		// published in between would reach the GPU a frame after its instances. Most of these are taken already;
		// sending them again is cheap and closes that gap.
		stageTransforms(mScene.added(), true);
		// The copies placed without an entity that moved: this frame's, the last one's kept for the motion.
		stageTransforms(mScene.moved());
	}

	void RenderSystem::uploadScene() {
		auto* rhi = Engine::instance()->rhi();
		auto upload = std::exchange(mUpload, {});
		if (upload.transformCapacity > 0) {
			// The RHI keeps a destroyed buffer until the frames that may still bind it have finished.
			rhi->destroyBuffer(transforms);
			createSceneBuffers(upload.transformCapacity);
			for (uint32_t slot = 0; slot < mGpuFrames; ++slot) {
				rhi->updateDescriptorSets({
					{ mFrameSet[slot], 1, {{ transforms }} },
				});
			}
		}
		if (upload.boneCapacity > 0) {
			makeBoneBuffers(upload.boneCapacity);
		}
		mMoved.upload(*rhi, transforms, std::move(upload.transforms));
		bindGpuFrame();
		bindMoved();
		for (const auto& pose : upload.bones) {
			const size_t offset = pose.offset * sizeof(Math::Mat4);
			const size_t size = pose.slots.size() * sizeof(Math::Mat4);
			rhi->updateBuffer(bones, offset, size, pose.slots.data());
			rhi->updateBuffer(prevBones, offset, size, pose.previous.empty() ? pose.slots.data() : pose.previous.data());
		}
		mScene.upload();
		// Before the frame is recorded, so new materials go up with the frame's queued uploads; the passes' own upload()
		// calls then find nothing to send. Sent after the list began, Vulkan would submit and wait for each one.
		mMaterials.upload();
	}

	bool RenderSystem::passesChange() const {
		std::vector<std::string> given;
		for (size_t i = 0; i < mPassEntries.size(); ++i) {
			const bool want = wanted(i, given);
			if (want != static_cast<bool>(mRenderPasses[i])) {
				return true;
			}
			if (want) {
				given.insert(given.end(), mPassEntries[i].gives.begin(), mPassEntries[i].gives.end());
			}
		}
		return false;
	}

	void RenderSystem::debugUpdate(float dt) {
	}

	void RenderSystem::bindGpuFrame() {
		if (mGpuFrames == 0) {
			return;
		}
		auto* rhi = Engine::instance()->rhi();
		const uint32_t slot = Render::frameSlot();
		cameraMatricesUBO = mCameraUbo[slot];
		frameSet = mFrameSet[slot];
		mRenderData.transformsSSBO = transforms;
		mRenderData.bonesSSBO = bones;
		mRenderData.movedBeforeSSBO = mMoved.before();
		mRenderData.movedPlacesSSBO = mMoved.slots();
		mRenderData.prevBonesSSBO = prevBones;
		mRenderData.cameraMatricesUBO = cameraMatricesUBO;
		mRenderData.cameraMatricesPostUBO = mCameraUboPost[slot];
	}

	void RenderSystem::updateTerrainPatch() {
		auto* rhi = Engine::instance()->rhi();
		// The ground drawn dense near the camera (TerrainPatch): how deep the mesh under it goes, its grid and its square in
		// the camera block's last three lanes, its heights at binding 35, its shifts at 36.
		const auto& patch = Render::terrainPatch();
		// And after them the picture's size and the sun, as the passes' prepare left them: a relief's tessellation cuts its
		// triangles by pixels, and its parallax traces its own shadow towards the sun.
		const auto& window = Engine::instance()->getWindow()->getScreenData();
		const float width = static_cast<float>((std::max)(1, window.renderW));
		const float height = static_cast<float>((std::max)(1, window.renderH));
		Math::Vec4 sun{ 0.f, 1.f, 0.f, 0.f };
		if (const auto* csm = mRenderData.frame.data<Render::CsmFrame>(Render::FrameId::Csm); csm && csm->lightDirection.length() > 1e-4f) {
			const auto towards = -Math::normalize(csm->lightDirection);
			sun = { towards.x, towards.y, towards.z, 1.f };
		}
		// How the ground drawn dense is cut by its tessellation (g_buffer_ground.tesc), in the first lane's y and z: the
		// pixels a piece of it comes out on the screen at the least, and the pixels its shape may stray from its pieces;
		// pixels of a screen 1080 lines high, whatever the frame's own (sfeLodPixelsPerUnit).
		static float& edgePixels = SFE::Params::value("Ground", "patchEdgePixels", 8.f, { .help = "How many pixels on a "
			"screen 1080 lines high (whatever the frame's own) a piece of the ground drawn dense near the camera "
			"(TerrainPatch) comes out at the least, as its tessellation cuts the mesh's triangles: fewer, finer far off and "
			"costlier, its shader run for pieces a pixel or two high; never finer than the square's spacing.", .min = 1.f, .max = 64.f });
		static float& strayPixels = SFE::Params::value("Ground", "patchStrayPixels", 0.5f, { .help = "How many pixels on "
			"a screen 1080 lines high (whatever the frame's own) the shape the application gives the ground drawn dense (sfeUserGroundOffset: a rut, a print) may "
			"stray from the pieces its tessellation cuts the mesh's triangles into: more, fewer pieces where it bends, "
			"cheaper and coarser.", .min = 0.05f, .max = 16.f });
		// The last lane's x: the levels of detail the surfaces' textures are read finer by where the temporal resolve draws
		// the render up (log2 of the render's width over the picture's, -1 at half): each read as the picture's own pixel
		// would, the detail the resolve gathers over the frames there to gather (sfe_gbuffer_surface.glsl, the ground's).
		const float textureBias = window.postW > window.renderW
			? std::log2(static_cast<float>(window.renderW) / static_cast<float>(window.postW)) : 0.f;
		// The first lane's w: the copy the patch is drawn over (sfeUnderPatch), as a float, whole up to 2^24 entities (a
		// whole number's bits in a float lane are lost on D3D11); -1 none.
		const float host = patch.host == ecss::INVALID_ID ? -1.f : static_cast<float>(patch.host);
		const Math::Vec4 lanes[] = { { patch.deepest, edgePixels, strayPixels, host }, patch.grid, patch.square,
			{ width, height, 1.f / width, 1.f / height }, sun, { textureBias, 0.f, 0.f, 0.f } };
		static_assert(offsetof(SfeRenderMatrices, patchGrid) == offsetof(SfeRenderMatrices, patchDeepest) + sizeof(Math::Vec4)
			&& offsetof(SfeRenderMatrices, patchSquare) == offsetof(SfeRenderMatrices, patchDeepest) + 2 * sizeof(Math::Vec4)
			&& offsetof(SfeRenderMatrices, screen) == offsetof(SfeRenderMatrices, patchDeepest) + 3 * sizeof(Math::Vec4)
			&& offsetof(SfeRenderMatrices, sun) == offsetof(SfeRenderMatrices, patchDeepest) + 4 * sizeof(Math::Vec4)
			&& offsetof(SfeRenderMatrices, detail) == offsetof(SfeRenderMatrices, patchDeepest) + 5 * sizeof(Math::Vec4)
			&& sizeof(SfeRenderMatrices) == 656, "the last six lanes of SfeRenderMatrices (sfe_render_matrices.glsl) one after another, 656 bytes in all");
		rhi->updateBuffer(cameraMatricesUBO, offsetof(SfeRenderMatrices, patchDeepest), sizeof(lanes), lanes);
		updatePostCamera(lanes);
		// Rewritten only when the producer publishes other heights.
		const auto heights = Render::terrainPatchHeights();
		const auto shifts = Render::terrainPatchShifts();
		// Both read with the one nearest sampler, made with the render system: the two textures say what was written.
		const std::pair ids{ heights.first.id, shifts.first.id };
		const auto [written, fresh] = mFrameSetPatchHeights.try_emplace(frameSet.id, ids);
		if (fresh || written->second != ids) {
			written->second = ids;
			rhi->updateDescriptorSets({ { .set = frameSet, .binding = 35, .images{ { heights.first, heights.second } } },
				{ .set = frameSet, .binding = 36, .images{ { shifts.first, shifts.second } } } });
		}
	}

	void RenderSystem::bindMoved() {
		const std::pair ids{ mMoved.before().id, mMoved.slots().id };
		const auto [written, fresh] = mFrameSetMoved.try_emplace(frameSet.id, ids);
		if (fresh || written->second != ids) {
			written->second = ids;
			Engine::instance()->rhi()->updateDescriptorSets({ { .set = frameSet, .binding = 8, .buffers{ { mMoved.before() } } },
				{ .set = frameSet, .binding = 70, .buffers{ { mMoved.slots() } } } });
		}
	}

	void RenderSystem::updateEntityWords() {
		// Each entity's words (EntityUser): those written since the last frame go up, then binding 37 is the store's
		// buffer, written again when a grow has replaced it.
		auto& words = Render::EntityUser::instance();
		words.upload();
		const auto buffer = words.buffer();
		const auto [written, fresh] = mFrameSetWords.try_emplace(frameSet.id, buffer.id);
		if (fresh || written->second != buffer.id) {
			written->second = buffer.id;
			Engine::instance()->rhi()->updateDescriptorSets({ { .set = frameSet, .binding = 37, .buffers{ { buffer } } } });
		}
	}

	void RenderSystem::createGpuFrameResources(const uint32_t slot) {
		auto* rhi = Engine::instance()->rhi();
		Render::BufferDesc uboDesc;
		uboDesc.size = sizeof(SfeRenderMatrices);
		uboDesc.usage = Render::BufferUsage::Uniform;
		uboDesc.cpuAccess = Render::CpuAccess::Write;
		uboDesc.debugName = "CameraMatricesUBO";
		mCameraUbo[slot] = rhi->createBuffer(uboDesc);
		uboDesc.debugName = "CameraMatricesPostUBO";
		mCameraUboPost[slot] = rhi->createBuffer(uboDesc);

		mFrameSet[slot] = rhi->allocateDescriptorSet(frameSetLayout);
		rhi->updateDescriptorSets({
			{ mFrameSet[slot], 5, {{ mCameraUbo[slot] }} },
			{ mFrameSet[slot], 1, {{ transforms }} },
			{ mFrameSet[slot], 2, {{ bones }} },
			{ mFrameSet[slot], 8, {{ mMoved.before() }} },
			{ mFrameSet[slot], 70, {{ mMoved.slots() }} },
			{ mFrameSet[slot], 9, {{ prevBones }} },
		});
	}

	void RenderSystem::createSceneBuffers(const size_t capacity) {
		auto* rhi = Engine::instance()->rhi();
		// CpuAccess::None: device-local, written only through updateBuffer, which on Vulkan is copied
		// in the frame's own command list instead of racing the frames still in flight.
		Render::BufferDesc transformDesc;
		transformDesc.size = sizeof(Math::Mat4) * capacity;
		transformDesc.usage = Render::BufferUsage::Storage;
		transformDesc.cpuAccess = Render::CpuAccess::None;
		transformDesc.debugName = "TransformsSSBO";
		transformDesc.always = "a place for every entity";
		transforms = rhi->createBuffer(transformDesc);
		mMoved.make(*rhi, capacity);

		mGpuCapacity = capacity;
	}

	void RenderSystem::ensureGpuCapacity(ecss::EntityId id) {
		const size_t needed = static_cast<size_t>(id) + 1;
		if (needed <= mGpuCapacity) {
			return;
		}

		const size_t newCap = Render::roomWithSpare(needed, 4096);

		// Made with the frame's upload (uploadScene). The new buffers start empty: everything live goes up again, and what
		// was taken for the old ones does not.
		mGpuCapacity = newCap;
		mUpload.transformCapacity = newCap;
		stageAllTransforms();
	}

	void RenderSystem::stageAllTransforms() {
		mUpload.transforms.clear();
		std::vector<ecss::EntityId> ids;
		for (auto [entId, comp] : ECSHandler::registry().view<const ComponentsModule::TransformMatComp>()) {
			ids.push_back(entId);
		}
		const auto placed = mScene.placedIds();
		ids.insert(ids.end(), placed.begin(), placed.end());
		std::sort(ids.begin(), ids.end());
		// Into tables just made: where each stands is where it stood.
		stageTransforms(ids, true);
	}

	namespace {
		// How many pose boxes the entity's meshes are read by: told of its skeleton, or of the meshes where it has none.
		uint32_t poseBoxesOf(const ecss::EntityId entity) {
			auto& registry = ECSHandler::registry();
			uint32_t count = 0;
			if (const auto skeleton = registry.pinComponent<const ComponentsModule::ArmatureComponent>(entity); skeleton && skeleton->armature.poseBoxes) {
				count = skeleton->armature.poseBoxes->count;
			}
			if (const auto meshes = registry.pinComponent<const ComponentsModule::MeshComponent>(entity)) {
				for (const auto& node : meshes->meshGraph) {
					if (node.value.skinned) {
						const auto skinned = MeshVaoRegistry::instance()->meshEntry(node.value.meshId).skinned;
						count = (std::max)(count, skinned >= 2u ? skinned - 1u : 0u);
					}
				}
			}
			return count;
		}
	}

	RenderSystem::BoneRange RenderSystem::boneRange(const ecss::EntityId entity) {
		// An id destroyed and taken again before the release was processed: the range held is the old entity's,
		// and releasing it later would free it under the new one.
		bool destroyed = false;
		{
			std::lock_guard lock(mGpuDirtyMutex);
			if (const auto it = std::find(mDestroyedBones.begin(), mDestroyedBones.end(), entity); it != mDestroyedBones.end()) {
				mDestroyedBones.erase(it);
				destroyed = true;
			}
		}
		if (destroyed) {
			releaseBones(entity);
		}
		if (const auto it = mBoneRanges.find(entity); it != mBoneRanges.end()) {
			return it->second;
		}
		auto& registry = ECSHandler::registry();
		uint32_t count = 0;
		uint32_t bounds = poseBoxesOf(entity);
		if (const auto armature = registry.pinComponent<const ComponentsModule::ArmatureComponent>(entity)) {
			count = static_cast<uint32_t>(armature->armature.bones.size());
		}
		if (count == 0) {
			if (const auto pose = registry.pinComponent<const ComponentsModule::ArmatureBonesComponent>(entity)) {
				count = static_cast<uint32_t>(pose->boneMatrices.size());
			}
		}
		if (count == 0) {
			// A copy placed without an entity, posed by bones of its own (GpuScene::posePlaced): room for its shape's pose
			// boxes, which it has none of (the cull keeps to its parts' bind boxes, grown as a skin's).
			if (const auto* pose = mScene.placedPose(entity)) {
				count = static_cast<uint32_t>(pose->size());
				bounds = mScene.placedPoseBounds(entity);
			}
		}
		if (count == 0) {
			return {};
		}

		// Free ranges count raw slots: the bounds and the bones together.
		const uint32_t slots = bounds + count;
		BoneRange range{ 0, count, bounds };
		const auto fit = std::find_if(mFreeBoneRanges.begin(), mFreeBoneRanges.end(), [slots](const BoneRange& r) { return r.count >= slots; });
		if (fit != mFreeBoneRanges.end()) {
			range.offset = fit->offset + bounds;
			fit->offset += slots;
			fit->count -= slots;
			if (fit->count == 0) {
				mFreeBoneRanges.erase(fit);
			}
		}
		else {
			range.offset = static_cast<uint32_t>(mBonesUsed) + bounds;
			mBonesUsed += slots;
			if (mBonesUsed > mBoneCapacity) {
				const size_t capacity = Render::roomWithSpare(mBonesUsed, mBoneCapacity);
				mBoneRanges.emplace(entity, range);
				growBones(capacity); // every range goes up again, this one included
				return range;
			}
		}
		mBoneRanges.emplace(entity, range);
		// Its pose goes up with the next upload, until an animation writes it on the GPU.
		markGpuDirty(mGpuDirtyBones, entity);
		return range;
	}

	void RenderSystem::releaseBones(const ecss::EntityId entity) {
		mLastBones.erase(entity);
		const auto it = mBoneRanges.find(entity);
		if (it == mBoneRanges.end()) {
			return;
		}
		const BoneRange range{ it->second.offset - it->second.bounds, it->second.count + it->second.bounds };
		mBoneRanges.erase(it);
		auto next = std::lower_bound(mFreeBoneRanges.begin(), mFreeBoneRanges.end(), range.offset,
			[](const BoneRange& r, uint32_t offset) { return r.offset < offset; });
		next = mFreeBoneRanges.insert(next, range);
		if (next + 1 != mFreeBoneRanges.end() && next->offset + next->count == (next + 1)->offset) {
			next->count += (next + 1)->count;
			mFreeBoneRanges.erase(next + 1);
		}
		if (next != mFreeBoneRanges.begin() && (next - 1)->offset + (next - 1)->count == next->offset) {
			(next - 1)->count += next->count;
			mFreeBoneRanges.erase(next);
		}
	}

	void RenderSystem::growBones(const size_t capacity) {
		// Made with the frame's upload (uploadScene); offsets stay where they were, and every pose goes up again into the
		// new buffers once the frame's ranges are all given (RenderSystem::update).
		mBoneCapacity = capacity;
		mUpload.boneCapacity = capacity;
		mUpload.bonesGrown = true;
	}

	void RenderSystem::makeBoneBuffers(const size_t capacity) {
		auto* rhi = Engine::instance()->rhi();
		// The RHI keeps a destroyed buffer until the frames that may still bind it have finished.
		rhi->destroyBuffer(bones);
		rhi->destroyBuffer(prevBones);
		Render::BufferDesc boneDesc;
		boneDesc.size = sizeof(Math::Mat4) * capacity;
		boneDesc.usage = Render::BufferUsage::Storage;
		boneDesc.cpuAccess = Render::CpuAccess::None;
		boneDesc.debugName = "BonesSSBO";
		boneDesc.always = "every skeleton is posed by it";
		bones = rhi->createBuffer(boneDesc);
		boneDesc.debugName = "PrevBonesSSBO";
		boneDesc.always = "every skeleton is posed by it";
		prevBones = rhi->createBuffer(boneDesc);
		for (uint32_t slot = 0; slot < mFrameSet.size(); ++slot) {
			if (mFrameSet[slot]) {
				rhi->updateDescriptorSets({
					{ mFrameSet[slot], 2, {{ bones }} },
					{ mFrameSet[slot], 9, {{ prevBones }} },
				});
			}
		}
		bindGpuFrame();
	}

	void RenderSystem::markGpuDirty(std::vector<ecss::EntityId>& list, const ecss::EntityId id) {
		std::lock_guard lock(mGpuDirtyMutex);
		list.push_back(id);
	}

	void RenderSystem::stageTransforms(const std::vector<ecss::EntityId>& sortedIds, const bool previousToo) {
		auto& registry = ECSHandler::registry();
		// Consecutive ids go up as one range, so a spawned chunk is one copy rather than one per entity.
		std::vector<Math::Mat4> run;
		ecss::EntityId runStart = 0;
		const auto flush = [&] {
			if (!run.empty()) {
				mUpload.transforms.push_back({ static_cast<size_t>(runStart), std::move(run), previousToo });
				run.clear();
			}
		};
		for (const auto id : sortedIds) {
			if (static_cast<size_t>(id) >= mGpuCapacity) {
				break;
			}
			const auto comp = registry.pinComponent<const ComponentsModule::TransformMatComp>(id);
			// A copy placed without an entity (GpuScene::place) has its transform with the scene.
			const auto placed = comp ? std::nullopt : mScene.placedTransform(id);
			if (!comp && !placed) {
				flush();
				continue;
			}
			if (!run.empty() && id != runStart + run.size()) {
				flush();
			}
			if (run.empty()) {
				runStart = id;
			}
			run.push_back(comp ? comp->mTransform : *placed);
		}
		flush();
	}

	namespace {
		// The pose boxes of a skeleton posed by hand (`skins`, the bone matrices as the component has them), as animateBones.cs
		// writes a played one's into `slots`, the last box first. Left empty, the cull would keep to the bind pose, and a part
		// posed far from it, a tool in the hands, would be culled where it is drawn.
		void writePoseBoxes(const ecss::EntityId entity, const std::vector<Math::Mat4>& skins, const uint32_t bounds, std::vector<Math::Mat4>& slots) {
			const auto skeleton = ECSHandler::registry().pinComponent<const ComponentsModule::ArmatureComponent>(entity);
			// None where the range has no room for them: it was made for another model of the entity's.
			if (!skeleton || !skeleton->armature.poseBoxes || skeleton->armature.poseBoxes->count > bounds) {
				return;
			}
			uint32_t slot = 0;
			for (const auto& box : skeleton->armature.poseBoxes->posed(skins)) {
				auto& to = slots[bounds - 1 - slot++];
				to[0] = Math::Vec4(box.lo, 1.f);
				to[1] = Math::Vec4(box.hi, 1.f);
			}
		}
	}

	void RenderSystem::stageBones(const std::vector<ecss::EntityId>& sortedIds) {
		auto& registry = ECSHandler::registry();
		for (const auto id : sortedIds) {
			// An entity's pose, or a placed copy's (GpuScene::posePlaced).
			const auto armature = registry.pinComponent<const ComponentsModule::ArmatureBonesComponent>(id);
			const auto* matrices = armature ? &armature->boneMatrices : mScene.placedPose(id);
			if (!matrices || matrices->empty()) {
				continue;
			}
			const auto range = boneRange(id);
			const size_t boneCount = (std::min)(matrices->size(), static_cast<size_t>(range.count));
			if (boneCount == 0) {
				continue;
			}
			// Empty bounds, so the cull falls back to the bind pose until an animation writes them. An animation,
			// playing or stopped, writes the bones straight into the buffer in AnimationComputePass, after this upload.
			const bool animated = [&] {
				const auto anim = registry.pinComponent<const ComponentsModule::AnimationComponent>(id);
				// Posed by hand, the clip is not what is drawn: the bones written into the component are.
				return anim && anim->mCurrentAnimation && !anim->mPosedByHand;
			}();
			std::vector<Math::Mat4> slots(range.bounds + (animated ? 0 : boneCount));
			for (uint32_t i = 0; i < range.bounds; ++i) {
				slots[i][0] = Math::Vec4(1.f);
				slots[i][1] = Math::Vec4(-1.f);
			}
			if (!animated) {
				std::copy_n(matrices->begin(), boneCount, slots.begin() + range.bounds);
				writePoseBoxes(id, *matrices, range.bounds, slots);
			}
			if (!slots.empty()) {
				// What the bones were last frame, for the motion vectors. A pose written here and left alone does not
				// move, so last frame's is this one -- without that, the first frames of a static pose would have
				// motion vectors pointing at whatever the buffer held. A pose written afresh every frame does move,
				// though, and handing it its own bones as the last frame's tells the temporal pass the skin stood
				// still while it swept across the screen, which smears it. So that one is remembered.
				auto& was = mLastBones[id];
				const bool moving = !animated && was.size() == slots.size();
				SceneUpload::Bones pose;
				pose.offset = static_cast<size_t>(range.offset - range.bounds);
				pose.previous = moving ? was : std::vector<Math::Mat4>{};
				if (animated) {
					mLastBones.erase(id);   // the device writes this one's bones; nothing to remember here
				}
				else {
					was = slots;
				}
				pose.slots = std::move(slots);
				mUpload.bones.push_back(std::move(pose));
			}
		}
	}

	void RenderSystem::notify(Task task) {
		if (task.type == TRAHSFORM_RELOADED) {
			auto& registry = ECSHandler::registry();
			const bool first = !registry.hasComponent<ComponentsModule::TransformMatComp>(task.entity);
			registry.addComponent<ComponentsModule::TransformMatComp>(task.entity, static_cast<TransformComponent*>(task.customData)->getTransform());
			markGpuDirty(mGpuDirtyTransforms, task.entity);
			if (first) {
				// The scene skips an entity with no transform yet, so one whose mesh came first is read again now.
				mScene.markEntity(task.entity);
			}
		}
		else if (task.type == ARMATURE_UPDATED) {
			markGpuDirty(mGpuDirtyBones, task.entity);
			markGpuDirty(mDirtyAnimations, task.entity);
			// Its instances carry the bone offset, which the armature decides: read again where that has changed.
			mScene.markBones(task.entity);
		}
		else if (task.type == ANIMATION_UPDATED) {
			markGpuDirty(mDirtyAnimations, task.entity);
		}
		else if (task.type == MATERIAL_UPDATED) {
			mScene.markEntity(task.entity);
		}
		else if (task.type == MESH_UPDATED) {
			mScene.markEntity(task.entity);
		}
		else if (task.type == AABB_UPDATED) {
			// Where it stands now, for the near fade (GpuScene::markBounds).
			mScene.markBounds(task.entity);
		}
		else if (task.type == ENTITY_DESTROYED) {
			// Told before the id can be taken again: a new entity under it starts with no words.
			Render::EntityUser::instance().clear(task.entity);
			mScene.markEntity(task.entity);
			std::lock_guard lock(mGpuDirtyMutex);
			mDestroyedBones.push_back(task.entity);
			mDirtyAnimations.push_back(task.entity);
		}
	}

	std::vector<ecss::EntityId> RenderSystem::takeDirtyAnimations() {
		std::vector<ecss::EntityId> dirty;
		std::lock_guard lock(mGpuDirtyMutex);
		dirty.swap(mDirtyAnimations);
		return dirty;
	}

	void RenderSystem::placeEntry(Render::PassEntry entry, const size_t index) {
		const auto at = static_cast<std::ptrdiff_t>(index);
		mRenderPasses.insert(mRenderPasses.begin() + at, nullptr);
		mPassZones.insert(mPassZones.begin() + at, Debug::Profiler::intern(entry.name));
		mPassNames.insert(mPassNames.begin() + at, entry.name);
		mPassEntries.insert(mPassEntries.begin() + at, std::move(entry));
	}

	bool RenderSystem::wanted(const size_t index, const std::vector<std::string>& given) const {
		const auto& entry = mPassEntries[index];
		if (!entry.make || (entry.on && !entry.on(mRenderData))) {
			return false;
		}
		return std::all_of(entry.needs.begin(), entry.needs.end(),
			[&](const std::string& key) { return std::find(given.begin(), given.end(), key) != given.end(); });
	}

	bool RenderSystem::makePass(const size_t index, std::unique_ptr<Render::RenderPass> pass) {
		auto& entry = mPassEntries[index];
		if (!pass) {
			pass = entry.make();
		}
		if (!pass) {
			LogsModule::Logger::LOG_FATAL(false, "RenderSystem: the pass %s cannot be made", entry.name.c_str());
			entry.make = {};
			return false;
		}
		// Named before its init, which asks for its targets by its name; what it makes booked as its (RhiSwitch::makingFor).
		pass->mName = entry.name;
		auto* book = dynamic_cast<Render::RhiSwitch*>(Engine::instance()->rhi());
		const std::string maker = book ? book->making() : std::string();
		if (book) {
			book->makingFor((maker.empty() ? std::string() : maker + ": ") + "pass " + entry.name);
		}
		pass->init(mRenderData);
		if (book) {
			book->makingFor(maker);
		}
		mRenderPasses[index] = std::move(pass);
		return true;
	}

	void RenderSystem::targetsChanged() {
		++mRenderData.targetsVersion;
		mResources->targetsChanged();
	}

	void RenderSystem::letGoOf(const size_t index) {
		// Told of no scene once it is gone (SceneEvents.h), and what it gave others gone with it: a reader finds the key
		// empty, never the pass's destroyed objects.
		PropertiesModule::forgetSceneListenersOf(mRenderPasses[index].get());
		for (const auto& key : mPassEntries[index].gives) {
			mRenderData.frame.set(key.c_str(), {});
			mRenderData.frame.setData<void>(key.c_str(), nullptr);
		}
		mRenderPasses[index].reset();
	}

	void RenderSystem::settlePasses(const bool tell) {
		std::vector<std::string> given; // what the passes walked so far that exist give
		bool changed = false;
		const int frame = mRenderedFrames + 1;
		for (size_t i = 0; i < mPassEntries.size(); ++i) {
			const bool want = wanted(i, given);
			if (want && !mRenderPasses[i]) {
				bool made = false;
				Engine::instance()->rhi()->makeTogether([&] { made = makePass(i); });
				if (made) {
					changed = true;
					if (tell) {
						LogsModule::Logger::LOG_INFO("pass on: %s, frame %d", mPassNames[i].c_str(), frame);
					}
				}
			}
			else if (!want && mRenderPasses[i]) {
				letGoOf(i);
				changed = true;
				if (tell) {
					LogsModule::Logger::LOG_INFO("pass off: %s, frame %d", mPassNames[i].c_str(), frame);
				}
			}
			if (mRenderPasses[i]) {
				const auto& gives = mPassEntries[i].gives;
				given.insert(given.end(), gives.begin(), gives.end());
			}
		}
		if (changed) {
			targetsChanged();
		}
	}

	bool RenderSystem::passOn(const std::string_view name) const {
		const auto it = std::find(mPassNames.begin(), mPassNames.end(), name);
		return it != mPassNames.end() && mRenderPasses[static_cast<size_t>(it - mPassNames.begin())];
	}

	const Render::Resources& RenderSystem::resources() const {
		return *mResources;
	}

	bool RenderSystem::addRenderPass(Render::PassEntry entry, const std::string_view after) {
		// Made and initialised where the device is.
		if (!Render::DeviceThread::here()) {
			bool added = false;
			Render::DeviceThread::run([&] { added = addRenderPass(std::move(entry), after); }, "Add render pass");
			return added;
		}
		const auto anchor = std::find(mPassNames.begin(), mPassNames.end(), after);
		const char* refused = after.empty() ? "no pass named to go after"
			: anchor == mPassNames.end() ? "no pass of that name to go after"
			: entry.name.empty() ? "an entry with no name"
			: std::find(mPassNames.begin(), mPassNames.end(), entry.name) != mPassNames.end() ? "a name already in the list"
			: !entry.enabled ? "a disabled entry"
			: !entry.make ? "no way to make it" : nullptr;
		// Made now, whether it is to exist yet or not, so one that cannot be is refused here rather than at a frame.
		auto pass = refused ? std::unique_ptr<Render::RenderPass>() : entry.make();
		if (!refused && !pass) {
			refused = "it cannot be made";
		}
		if (refused) {
			LogsModule::Logger::LOG_ERROR("RenderSystem: pass \"%s\" not added after \"%s\": %s", entry.name.c_str(),
				std::string(after).c_str(), refused);
			return false;
		}
		const auto index = static_cast<size_t>(anchor - mPassNames.begin()) + 1;
		placeEntry(std::move(entry), index);
		// Initialised now if it is to exist, as the walk of the next frame would find, the keys given before it as they
		// stand; otherwise let go of uninitialised, and made again the first frame it is to exist.
		std::vector<std::string> given;
		for (size_t i = 0; i < index; ++i) {
			if (mRenderPasses[i]) {
				given.insert(given.end(), mPassEntries[i].gives.begin(), mPassEntries[i].gives.end());
			}
		}
		if (wanted(index, given) && makePass(index, std::move(pass))) {
			targetsChanged();
		}
		return true;
	}

	bool RenderSystem::removeRenderPass(const std::string_view name) {
		// Let go of where the device is.
		if (!Render::DeviceThread::here()) {
			bool removed = false;
			Render::DeviceThread::run([&] { removed = removeRenderPass(name); }, "Remove render pass");
			return removed;
		}
		const auto it = std::find(mPassNames.begin(), mPassNames.end(), name);
		if (it == mPassNames.end()) {
			return false;
		}
		const auto index = it - mPassNames.begin();
		if (mRenderPasses[static_cast<size_t>(index)]) {
			letGoOf(static_cast<size_t>(index));
			targetsChanged();
		}
		mRenderPasses.erase(mRenderPasses.begin() + index);
		mPassZones.erase(mPassZones.begin() + index);
		mPassEntries.erase(mPassEntries.begin() + index);
		mPassNames.erase(it);
		return true;
	}

	bool RenderSystem::settlePostSize() {
		auto& screen = Engine::instance()->getWindow()->getScreenData();
		const bool up = mRenderData.graphics.taa && (screen.renderW != screen.width || screen.renderH != screen.height);
		const int w = up ? screen.width : screen.renderW;
		const int h = up ? screen.height : screen.renderH;
		if (w == screen.postW && h == screen.postH) {
			return false;
		}
		screen.postW = w;
		screen.postH = h;
		return true;
	}

	void RenderSystem::updatePostCamera(const Math::Vec4 (&lanes)[6]) {
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		if (!mRenderData.cameraMatricesPostUBO || (screen.postW == screen.renderW && screen.postH == screen.renderH)) {
			return;
		}
		SfeRenderMatrices post = mRenderData.current;
		post.PVNoJitter = mRenderData.current.PV;
		post.prevPVNoJitter = mRenderData.prevPV;
		post.invProjection = Math::inverse(post.projection);
		post.invView = Math::inverse(post.view);
		post.patchDeepest = lanes[0];
		post.patchGrid = lanes[1];
		post.patchSquare = lanes[2];
		const float w = static_cast<float>((std::max)(1, screen.postW));
		const float h = static_cast<float>((std::max)(1, screen.postH));
		post.screen = { w, h, 1.f / w, 1.f / h };
		post.sun = lanes[4];
		post.detail = lanes[5];
		Engine::instance()->rhi()->updateBuffer(mRenderData.cameraMatricesPostUBO, 0, sizeof(SfeRenderMatrices), &post);
	}

	void RenderSystem::resize() {
		settlePostSize();
		Render::DeviceThread::run([this] {
			Engine::instance()->rhi()->waitIdle();
			for (auto& pass : mRenderPasses) {
				if (pass) {
					pass->resize(mRenderData);
				}
			}
			targetsChanged();
		}, "Render resize");
	}

	bool RenderSystem::shouldRunPass(size_t passIndex) const
	{
		// A pass that exists, by its own predicate (PassEntry::runs); one with none runs every frame.
		if (passIndex >= mRenderPasses.size() || !mRenderPasses[passIndex]) {
			return false;
		}
		const auto& runs = mPassEntries[passIndex].runs;
		return !runs || runs(mRenderData);
	}

	namespace {
		// The drawing's wait for what works beside it, among the passes' times on the graphics card.
		constexpr const char* kWaitsBeside = "Waits for the work beside";

		bool worksBesideAsked() {
			// Off: what the engine's own passes gain by it is what the drawing loses beside them (docs/extending.md).
			static bool& asked = Params::value("Render", "compute queue", false, { .help = "Whether passes of dispatches alone "
				"(PassEntry::beside: the ambient occlusion, the rays of the sky's cover) work on the graphics card's compute queue "
				"while it draws the shadow maps, where it has one; off, each in its place among the drawing." });
			return asked;
		}
	}

	std::vector<Render::PassRun> RenderSystem::passRuns(const bool beside) const {
		std::vector<Render::PassRun> runs(mRenderPasses.size());
		for (size_t i = 0; i < runs.size(); ++i) {
			runs[i].runs = shouldRunPass(i);
			const auto& until = mPassEntries[i].besideUntil;
			if (!beside || until.empty()) {
				continue;
			}
			if (const auto found = std::find(mPassNames.begin(), mPassNames.end(), until); found != mPassNames.end()) {
				runs[i].until = static_cast<size_t>(found - mPassNames.begin());
			}
		}
		return runs;
	}

	void RenderSystem::renderFrame()
	{
		using Clock = std::chrono::steady_clock;
		const auto ms = [](Clock::time_point from, Clock::time_point to) {
			return std::chrono::duration<float, std::milli>(to - from).count();
		};
		// A span of the frame for the profiler, from the same readings of the clock as the times kept here.
		const auto profile = [](const char* name, Clock::time_point from, Clock::time_point to) {
			Debug::Profiler::zone(name, from.time_since_epoch().count(), to.time_since_epoch().count());
		};

		auto* info = RenderDebugInfo::instance();
		info->objectsRendered = 0;
		info->verticesRendered = 0;
		info->passCount = 0;

		const auto tFrame = Clock::now();

		auto rhi = Engine::instance()->rhi();
		info->takeGpuSpans(rhi->gpuSpans());
		profile("GPU spans", tFrame, Clock::now());
		// The scene's error budget stepped by the GPU's time over the passes that draw its views, before any of them culls.
		{
			float ms = -1.f;
			if (info->gpuTimed && !info->gpuTimes.empty()) {
				ms = 0.f;
				for (const char* pass : { "Geometry", "CascadedShadow", "ShadowMaps", "SkyCover", "PointLight" }) {
					ms += info->gpuMsOf(pass);
				}
			}
			mScene.stepBudget(ms);
			info->geometryMs = mScene.budget().smoothed();
			info->errorScale = mScene.budget().scale();
			info->errorHeld = mScene.budget().held();
		}

		// One diagnostic frame can snapshot every pass in turn. That needs each pass submitted on
		// its own so the GPU has actually produced the image before it is read back, which is far
		// too expensive for a normal frame -- hence the narrow condition.
		++mRenderedFrames;
		// Said once, as the first frame finds them, after the systems' order the system manager has just written.
		if (mRenderedFrames == 1) {
			std::vector<std::string> off;
			for (size_t i = 0; i < mPassNames.size(); ++i) {
				if (!mRenderPasses[i]) {
					off.push_back(mPassNames[i]);
				}
			}
			writePassOrder(mPassNames, off);
		}
		const auto& capture = Engine::instance()->config().capture;
		const bool dumpPasses = capture.enabled
			&& !capture.passDumpDir.empty()
			&& mRenderedFrames == capture.frame;
		PassDumpWriter passDump(dumpPasses ? capture.passDumpDir : std::string{});
		passDump.seed(mRenderData.frame);

		// What nothing has used for a while let go of, before any pass asks for its own; the framebuffers over the frame's
		// targets with it, which may be over some of that.
		if (Render::IdleKept::sweep(std::chrono::duration<double>(tFrame.time_since_epoch()).count()) > 0) {
			targetsChanged();
		}
		// And what was made to stay with no word why: said once a name, in the first seconds it is there.
		if (static uint32_t frames = 0; frames++ % 300 == 0) {
			static std::set<std::string> said;
			const auto* rhi = Engine::instance()->rhi();
			for (const auto& name : Render::madeForGoodUnsaid(rhi->textureGroups(), rhi->bufferGroups())) {
				if (said.insert(name).second) {
					LogsModule::Logger::LOG_ERROR("\"%s\" stays on the graphics card for good and does not say why: hold it while it is used "
						"(Render::WhileUsed), or give its description a reason (always)", name.c_str());
				}
			}
		}

		// No frame-wide bind here: every pass binds its own sets against its pipeline, as Vulkan requires, and a bind
		// with no pipeline would be kept by OpenGL alone and hide a pass that forgot one.
		// Each pass's prepare a zone of its own, "Prepare <pass>": a long "Prepare passes" names the pass it was in.
		static std::unordered_map<const char*, const char*> prepareZones;
		for (size_t i = 0; i < mRenderPasses.size(); ++i) {
			if (shouldRunPass(i)) {
				const auto tPrepare = Clock::now();
				mRenderPasses[i]->prepare(mRenderData);
				auto& zone = prepareZones[mPassZones[i]];
				if (!zone) {
					zone = Debug::Profiler::intern(std::string("Prepare ") + mPassZones[i]);
				}
				profile(zone, tPrepare, Clock::now());
			}
		}
		// After prepare, before the frame's commands: what the producers published in theirs (the ground drawn dense, the
		// entities' words, the application's frame data) goes up and into the sets, device-local writes among it queued
		// in the frame.
		const auto tChannels = Clock::now();
		updateTerrainPatch();
		updateEntityWords();
		// The limbs the models loaded since name, and the numbers they are moved by; binding 38 written again as the
		// buffer is replaced.
		Render::Limbs::instance().upload();
		Render::Limbs::instance().bind(*Engine::instance()->rhi(), frameSet);
		MeshVaoRegistry::instance()->bindPull(*Engine::instance()->rhi(), frameSet);
		Render::Decals::instance().prepare(*Engine::instance()->rhi());
		Render::UserFrameSet::instance().write();
		const auto tBegin = Clock::now();
		profile("Frame channels", tChannels, tBegin);
		info->prepareMs = ms(tFrame, tBegin);
		profile("Prepare passes", tFrame, tBegin);
		auto cmd = rhi->beginCommandList(Render::CommandListType::Graphics);
		const auto tBegun = Clock::now();
		info->waitMs = ms(tBegin, tBegun);
		profile(Debug::Profiler::kWaitGpu, tBegin, tBegun);
		rhi->cmdGpuMark(cmd, nullptr, false);
		// The meshes' buffers laid again since the last frame filled from the old ones, before any pass draws from them.
		MeshVaoRegistry::instance()->recordMoves(cmd);
		mMoved.record(*rhi, cmd, transforms);
		// Dumped a pass at a time, each is submitted alone: none goes beside another.
		const auto runs = passRuns(!dumpPasses && rhi->worksBeside() && worksBesideAsked());
		const auto steps = Render::besideSteps(runs);
		Render::CommandListHandle beside{};
		for (size_t i = 0; i < mRenderPasses.size(); ++i) {
			if (steps[i].joins) {
				rhi->cmdJoin(cmd, beside);
				beside = {};
				// What the drawing waited for them, a span of its own and not the next pass's.
				rhi->cmdGpuMark(cmd, kWaitsBeside, true);
			}
			if (!runs[i].runs) {
				continue;
			}
			const auto tPass = Clock::now();
			if (steps[i].beside && !beside) {
				beside = rhi->cmdFork(cmd);
			}
			const auto list = steps[i].beside ? beside : cmd;
			rhi->cmdBeginRegion(list, mPassZones[i]);
			mRenderPasses[i]->render(mRenderData, list);
			rhi->cmdEndRegion(list);
			const auto tPassEnd = Clock::now();
			profile(mPassZones[i], tPass, tPassEnd);
			rhi->cmdGpuMark(list, mPassZones[i], true);
			if (info->passCount < static_cast<int>(std::size(info->passTimes))) {
				info->passTimes[info->passCount] = { mPassZones[i], ms(tPass, tPassEnd), info->gpuMsOf(mPassZones[i]) };
				++info->passCount;
			}

			if (dumpPasses) {
				rhi->endCommandList(cmd);
				rhi->submit(cmd);
				rhi->waitIdle();
				passDump.write(i, mPassNames[i].c_str(), mRenderData.frame);
				cmd = rhi->beginCommandList(Render::CommandListType::Graphics);
			}
		}
		// What the frame's passes wrote for the CPU copied out where it reads it fast.
		mScene.endFrame(cmd);
		const auto tEnd = Clock::now();
		rhi->endCommandList(cmd);

		const auto tSubmit = Clock::now();
		profile("End list", tEnd, tSubmit);
		rhi->submit(cmd);
		const auto tSubmitted = Clock::now();
		info->submitMs = ms(tSubmit, tSubmitted);
		profile("Submit", tSubmit, tSubmitted);
		info->gpuMs = static_cast<float>(rhi->lastGpuMs());
		info->gpuTimed = rhi->timesGpu();
		{
			auto presentTex = mRenderData.frame.texture(Render::FrameId::Final);
			auto presentSampler = mRenderData.frame.sampler(Render::FrameId::Final);
			if (!presentTex) {
				presentTex = mRenderData.frame.texture(Render::FrameId::GBufferAlbedo);
				presentSampler = mRenderData.frame.sampler(Render::FrameId::GBufferAlbedo);
			}
			if (presentTex) {
				rhi->setPresentBlitSource(presentTex, presentSampler);
			}
		}
		// Asked of the bridge only if there is one: instance() would make it.
		if (RuntimeBridge::RuntimeBridge::isAlive() && RuntimeBridge::RuntimeBridge::instance()->publishEditorDisplay()) {
			SFE_PROFILE_ZONE("Stream frame");
			RuntimeBridge::RuntimeBridge::instance()->streamPresentedFrame();
		}

		const auto tPresent = Clock::now();
		rhi->present();
		const auto tPresented = Clock::now();
		info->presentMs = ms(tPresent, tPresented);
		profile(Debug::Profiler::kPresent, tPresent, tPresented);
		info->cpuMs = ms(tFrame, tPresented);
		// The whole frame, not just what this function took: the graph is about what the player feels.
		info->pushFrame(Engine::instance()->getDeltaTime() * 1000.f, info->gpuMs);
	}

	void RenderDebugInfo::takeGpuSpans(const std::vector<Render::RenderHardwareInterface::GpuSpan>& spans) {
		static constexpr const char* kOther = "other";
		gpuTimes.clear();
		size_t first = 0; // where the pass being read starts in gpuTimes
		float whole = 0.f;
		bool byShader = false;
		for (const auto& span : spans) {
			const auto ms = static_cast<float>(span.ms);
			whole += ms;
			// A pipeline's part of the pass, or the pass's rest; each once a pass, its spans summed.
			const char* part = span.endsPass || !span.label ? kOther : span.label;
			byShader |= !span.endsPass && span.label;
			auto it = std::find_if(gpuTimes.begin() + static_cast<std::ptrdiff_t>(first), gpuTimes.end(),
				[&](const GpuTime& time) { return time.shader == part; });
			if (it == gpuTimes.end()) {
				it = gpuTimes.insert(gpuTimes.end(), { nullptr, part, 0.f, span.beside });
			}
			it->ms += ms;
			if (!span.endsPass) {
				continue;
			}
			// The pass ends here: its parts kept if it was marked by pipeline, and its whole after them.
			if (byShader) {
				for (size_t i = first; i < gpuTimes.size(); ++i) {
					gpuTimes[i].pass = span.label;
				}
			}
			else {
				gpuTimes.resize(first);
			}
			gpuTimes.push_back({ span.label, nullptr, whole, span.beside });
			first = gpuTimes.size();
			whole = 0.f;
			byShader = false;
		}
		gpuTimes.resize(first);
	}

	namespace {
		RenderDebugInfo& shownInfo() {
			static RenderDebugInfo shown;
			return shown;
		}
	}

	const RenderDebugInfo& RenderDebugInfo::shown() {
		return shownInfo();
	}

	void RenderDebugInfo::takeShown() {
		shownInfo() = *instance();
	}

	float RenderDebugInfo::gpuMsOf(const char* pass) const {
		for (const auto& time : gpuTimes) {
			// By name: a pass's zone name is not the only pointer to its text.
			if (!time.shader && (time.pass == pass || std::strcmp(time.pass, pass) == 0)) {
				return time.ms;
			}
		}
		return 0.f;
	}

	RenderSystem::~RenderSystem() {
		// Everything it has on the device, while the RHI is still there and idle (Engine::~Engine waits first), unless it
		// was let go of already (the device being changed); then what the application wrote into the channels.
		mDeviceLife = {};
		if (!Render::DeviceLife::ended()) {
			letGoOfDevice();
		}
		Render::EntityUser::instance().destroy();
		Render::Limbs::instance().destroy();
		// The settings go with this system; the registry keeps their values until another binds them.
		Params::unbind(&mGraphics, &mGraphics + 1);
	}
}
