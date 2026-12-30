#pragma once
#include "renderModule/renderPasses/RenderPass.h"

namespace SFE::Render::RenderPasses {
	// The sun's shadow maps drawn, the cascades and their casters CascadedShadowPass chose earlier in the frame
	// (CascadedShadowPass::drawMaps; found by type, as the lighting finds what it reads). Apart from it so that they are drawn
	// once the scene's depth is there: little of the graphics card but its vertices' part works on them, and what is worked
	// out of the depth by dispatches alone goes on beside them (PassEntry::beside).
	class ShadowMapsPass : public RenderPass {
	public:
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;
	};
}
