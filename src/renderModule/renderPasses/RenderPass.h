#pragma once

#include <string>
#include <vector>

#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	namespace SystemsModule {
		struct RenderData;
		class RenderSystem;
	}
	namespace FrustumModule {
		struct Frustum;
	}
}

namespace SFE::Render {
	class RenderPass {
	public:
		virtual ~RenderPass() = default;
		// The pass's commands for the frame, on the device's thread (Render::DeviceThread), as everything else that touches
		// the device: init, prepare, resize, and its going.
		virtual void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) = 0;
		virtual void init(SystemsModule::RenderData& renderDataHandle) {}
		// On the main thread, before the frame goes to the device's (RenderSystem::update), for every pass that runs this
		// frame: what only the main thread may take -- the window's, the input's, the debug UI built (ImGui) -- for render to
		// draw. A pass made later in the frame has its render with no gather before it.
		virtual void gather(SystemsModule::RenderData& renderDataHandle) {}
		// Before the frame's first command list, for every pass that runs this frame: the place to write buffers
		// that live on the device, which Vulkan uploads with the frame's first submit.
		virtual void prepare(SystemsModule::RenderData& renderDataHandle) {}
		// The size the picture is drawn at (ViewportData::renderW, renderH) has changed, between frames with the device
		// idle (RenderSystem::resize): a pass with targets of that size makes them again at the new one and lets the
		// old ones go. A pass's init makes them the first time through it too.
		virtual void resize(SystemsModule::RenderData& renderDataHandle) {}
		// The name of the entry it was made for (PassEntry::name), given before its init: what its own screen targets are
		// named by in Render::Resources, `<name>.<what>`, so two entries of one class hold two sets of them.
		const std::string& name() const { return mName; }

	private:
		friend class SystemsModule::RenderSystem;
		std::string mName;
	};

	/// @brief One cascade being filled, as a pass that draws its own casters sees it.
	struct ShadowCascade {
		SystemsModule::RenderData& data;
		CommandListHandle cmd;
		/// @brief The light's view-projection for this cascade.
		const Math::Mat4& lightSpace;
		/// @brief What may cast into it: the cascade's volume, widened, and reaching towards the sun -- in one that holds
		/// only what stands near it (CsmFrame::firstWhole) no further than its near plane, past which what is drawn may be
		/// pressed onto that plane (pancaked) or left out alike.
		const FrustumModule::Frustum& casterVolume;
		/// @brief The direction the light travels.
		Math::Vec3 lightDirection;
		/// @brief Texels of the shadow map one metre covers, for dropping casters smaller than one.
		float texelsPerMetre = 0.f;
		uint32_t layer = 0;
		/// @brief Drawn for this frame's view alone, and drawn anew the next: what casts only where the view cannot see may
		/// be left out. False for one kept and read again after the view has moved (a far cascade), or for another view.
		bool forThisView = false;
	};

	/**
	 * @brief A pass that draws casters of its own into the shadow cascades.
	 *
	 * Grass, impostors and anything else a game draws outside the scene's mesh lists have to be in
	 * the shadow maps too. The shadow pass finds them by this interface among the passes it is given,
	 * so the engine does not name them: a game brings its own and they cast like everything else.
	 */
	class ShadowCasterPass {
	public:
		virtual ~ShadowCasterPass() = default;
		/// @brief Once before the cascades are drawn: uploads and bakes the casting needs.
		virtual void prepareShadows(SystemsModule::RenderData& data, CommandListHandle cmd) {}
		/// @brief Once the cascades drawn this frame are known, before the first of them is, outside a render pass
		/// (`cmd`): the place to cull its casters for all of them at once on the GPU. `cascades` are those drawn this
		/// frame, as drawShadowCasters will be given them; none on a frame that keeps every map as it was.
		virtual void cullShadowCasters(const std::vector<ShadowCascade>& cascades, CommandListHandle cmd) {}
		/// @brief Draw into one cascade, inside its render pass.
		virtual void drawShadowCasters(const ShadowCascade& cascade) = 0;
	};
}
