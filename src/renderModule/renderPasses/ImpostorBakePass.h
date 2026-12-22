#pragma once

#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The scene's impostors set to be made this frame (GpuScene::bakeImpostors, SceneImpostors), made before any view
	// draws: their shapes' parts drawn into the bake's frames and packed into their layers of the atlas, a few a frame.
	class ImpostorBakePass : public RenderPass {
	public:
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
	};
}
