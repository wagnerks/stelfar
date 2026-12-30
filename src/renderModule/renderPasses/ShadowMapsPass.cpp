#include "ShadowMapsPass.h"

#include "core/ECSHandler.h"
#include "renderModule/renderPasses/CascadedShadowPass.h"
#include "systemsModule/systems/RenderSystem.h"

using namespace SFE::Render::RenderPasses;

void ShadowMapsPass::render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) {
	for (const auto& pass : ECSHandler::getSystem<SystemsModule::RenderSystem>()->renderPasses()) {
		if (auto* sun = dynamic_cast<CascadedShadowPass*>(pass.get())) {
			sun->drawMaps(renderDataHandle, cmd);
		}
	}
}
