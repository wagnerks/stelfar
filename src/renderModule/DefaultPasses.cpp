#include "renderModule/PassList.h"

#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "renderModule/Environment.h"
#include "renderModule/GpuScene.h"
#include "renderModule/Particles.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "systemsModule/systems/RenderSystem.h"

#include "renderModule/renderPasses/AnimationComputePass.h"
#include "renderModule/renderPasses/CascadedShadowPass.h"
#include "renderModule/renderPasses/ContactGIPass.h"
#include "renderModule/renderPasses/DebugPass.h"
#include "renderModule/renderPasses/DoFPass.h"
#include "renderModule/renderPasses/FinalPass.h"
#include "renderModule/renderPasses/GeometryPass.h"
#include "renderModule/renderPasses/TransparentPass.h"
#include "renderModule/renderPasses/GUIPass.h"
#include "renderModule/renderPasses/ImpostorBakePass.h"
#include "renderModule/renderPasses/ImGuiPass.h"
#include "renderModule/renderPasses/LightingPass.h"
#include "renderModule/renderPasses/MediaPass.h"
#include "renderModule/renderPasses/ParticlePass.h"
#include "renderModule/renderPasses/PointLightPass.h"
#include "renderModule/renderPasses/ScatterPass.h"
#include "renderModule/renderPasses/SceneDepthPass.h"
#include "renderModule/renderPasses/ShadowMapsPass.h"
#include "renderModule/renderPasses/SkyCoverPass.h"
#include "renderModule/renderPasses/SkyCoverRaysPass.h"
#include "renderModule/renderPasses/EnvironmentPass.h"
#include "renderModule/renderPasses/SSAOPass.h"
#include "renderModule/renderPasses/SSRPass.h"
#include "renderModule/renderPasses/SSSPass.h"
#include "renderModule/PixelCost.h"
#include "renderModule/renderPasses/PixelCostPass.h"
#include "renderModule/renderPasses/SunShadowPass.h"
#include "renderModule/renderPasses/TAAPass.h"
#include "renderModule/renderPasses/TextOverlayPass.h"
#include "renderModule/renderPasses/VolumeLightPass.h"

namespace SFE::Render {
	namespace {
		using SystemsModule::GraphicsSettings;
		using SystemsModule::RenderData;

		// Made while its setting is on (the Graphics panel's "Passes"), let go of while it is off.
		PassEntry::On whileOn(bool GraphicsSettings::* setting) {
			return [setting](const RenderData& data) { return data.graphics.*setting; };
		}

		// While the scene has an environment (Render::Environment).
		bool withEnvironment(const RenderData&) {
			return Environment::present();
		}

		// While what stands over a point takes some of its sky (the Params number "Sky cover"/"strength").
		bool skyCovered(const RenderData&) {
			return RenderPasses::SkyCoverPass::strength() > 0.f;
		}

		// While anything keeps some sky out of where the eye stands: what stands over it or an enclosure.
		bool skyKeptOut(const RenderData& data) {
			return skyCovered(data) || data.ambient.count > 0;
		}

		// The transparent list can keep empty groups. Activate the pass only for live instances.
		bool transparentInScene(const RenderData&) {
			auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
			return renderSystem && renderSystem->scene().instances(GpuScene::List::Transparent) > 0;
		}

		// From the first particle let go, for good: what is let go comes and goes with play (a step in the water, a wheel
		// in the mud), and a pass made and destroyed with each burst would be a hitch with each.
		// Their passes are made with the renderer and run from then on (PassEntry::runs), not made the frame play first
		// wants them: that frame waited on the device's thread for all they make, the liquid's screen targets, pipelines
		// and sets 40-55 ms at 2560x1440, the first mud a wheel throws in a session held that long.
		template <typename T>
		PassEntry madeAhead(std::string name, PassEntry::Runs runs, std::vector<std::string> gives, std::vector<std::string> needs = {}) {
			auto entry = PassEntry::of<T>(std::move(name), std::move(runs));
			entry.gives = std::move(gives);
			entry.needs = std::move(needs);
			return entry;
		}

		// The fields' specks (rain, dust) are drawn with the particles, from the first of either.
		bool particlesToShow(const RenderData&) {
			return Particles::anyToShow();
		}

		bool dropsLetGo(const RenderData&) {
			return Particles::emitted(Particles::Look::Drop) > 0;
		}
	}

	PassList defaultPasses() {
		using namespace RenderPasses;
		const std::vector<std::string> liquid{ FrameId::LiquidHow, FrameId::LiquidWhere, FrameId::LiquidFacing };
		PassList list;
		list.append(PassEntry::of<AnimationComputePass>("AnimationCompute"));
		// The scene's impostors wanted made, before any view draws them.
		list.append(PassEntry::of<ImpostorBakePass>("ImpostorBake"));
		// The sun's cascades chosen and their casters culled, before the scene's own passes; drawn after its depth.
		list.append(PassEntry::of<CascadedShadowPass>("CascadedShadow"));
		list.append(PassEntry::feature<SkyCoverPass>("SkyCover", skyKeptOut, { SkyCoverPass::kMap, SkyCoverPass::kEye }));
		list.append(PassEntry::of<GeometryPass>("Geometry"));
		// The scatter's things (Render::Scatter: grass, flowers, reeds), into the G-buffer over the scene's opaque meshes
		// and into the sun's cascades; nothing drawn where no application declared a layer.
		list.append(PassEntry::of<ScatterPass>("Scatter"));
		// The ground Geometry drew in rounds, shaded where what is drawn into the G-buffer after Geometry (the scatter, an
		// application's passes put right after it) leaves it in sight; before the particles, which read it.
		list.append(PassEntry::of<GroundShadePass>("GroundShade"));
		list.append(madeAhead<ParticlePass>("Particles", particlesToShow, { FrameId::ParticleBuffer }));
		list.append(madeAhead<ParticleLiquidPass>("ParticleLiquid", dropsLetGo, liquid, { FrameId::ParticleBuffer }));
		list.append(PassEntry::of<SceneDepthPass>("SceneDepth"));
		// What dispatches alone make of the scene's depth for the lighting: beside the shadow maps, which keep the card's
		// vertices and depth busy, where the compute queue is asked for (Render/compute queue).
		list.append(PassEntry::feature<SSAOPass>("SSAO", whileOn(&GraphicsSettings::ssao), { FrameId::SsaoColor, FrameId::SsaoBlur })
			.beside("Lighting"));
		list.append(PassEntry::feature<SkyCoverRaysPass>(
			"SkyCoverRays", skyCovered, { SkyCoverRaysPass::kRays, SkyCoverRaysPass::kOwn }).beside("Lighting"));
		list.append(PassEntry::of<ShadowMapsPass>("ShadowMaps"));
		list.append(PassEntry::of<PointLightPass>("PointLight"));
		list.append(PassEntry::of<SunShadowPass>("SunShadow"));
		list.append(PassEntry::of<LightingPass>("Lighting"));
		list.append(PassEntry::feature<EnvironmentPass>("Environment", withEnvironment));
		list.append(PassEntry::feature<SSSPass>("SSS", whileOn(&GraphicsSettings::sss)));
		list.append(PassEntry::feature<ContactGIPass>("ContactGI", whileOn(&GraphicsSettings::contactGi)));
		list.append(PassEntry::feature<SSRPass>("SSR", whileOn(&GraphicsSettings::ssr)));
		list.append(PassEntry::feature<VolumeLightPass>("VolumeLight", whileOn(&GraphicsSettings::volumetric), { VolumeLightPass::kLight }));
		list.append(PassEntry::feature<MediaPass>("Media", MediaPass::active));
		list.append(PassEntry::feature<TransparentPass>("Transparent", transparentInScene));
		list.append(PassEntry::feature<TAAPass>("TAA", whileOn(&GraphicsSettings::taa)));
		list.append(madeAhead<ParticleClearLiquidPass>("ParticleClearLiquid", dropsLetGo, {}, liquid));
		list.append(madeAhead<ParticleSpritePass>("ParticleSprites", particlesToShow, {}, { FrameId::ParticleBuffer }));
		list.append(PassEntry::feature<DoFPass>("DoF", whileOn(&GraphicsSettings::dof)));
		list.append(PassEntry::of<FinalPass>("Final"));
		// While the pixel cost view is on, and while an ask of it waits: what the pass takes up before the frame's commands,
		// turning it off among them (Render::PixelCost).
		list.append(PassEntry::feature<PixelCostPass>("PixelCost", [](const RenderData&) { return pixelCostBusy(); }));
		list.append(PassEntry::of<GUIPass>("GUI"));
		// Not on a frame that goes to an editor alone (published to it, nothing shown on the screen). The flag is the
		// bridge's to set, so with no bridge there is no such frame.
		list.append(PassEntry::of<DebugPass>("Debug", [](const RenderData&) {
			return !(RuntimeBridge::RuntimeBridge::isAlive() && RuntimeBridge::RuntimeBridge::instance()->publishEditorDisplay()
				&& !Engine::instance()->presentToScreen());
		}));
		// Kept as an anchor, never made.
		auto overlay = PassEntry::of<TextOverlayPass>("TextOverlay");
		overlay.enabled = false;
		list.append(std::move(overlay));
		// Only on a frame shown on the screen: the debug UI is no part of a picture that goes elsewhere.
		list.append(PassEntry::of<ImGuiPass>("ImGui", [](const RenderData&) { return Engine::instance()->presentToScreen(); }));
		return list;
	}
}
