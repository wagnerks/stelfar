#include "ImpostorBakePass.h"

#include "renderModule/GpuScene.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render::RenderPasses {
	void ImpostorBakePass::render(SystemsModule::RenderData& renderDataHandle, const Render::CommandListHandle cmd) {
		if (renderDataHandle.scene) {
			renderDataHandle.scene->bakeImpostors(cmd);
		}
	}
}
