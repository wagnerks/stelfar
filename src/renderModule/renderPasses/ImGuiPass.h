#pragma once

#include "renderModule/ImGuiRHI.h"
#include "renderModule/renderPasses/RenderPass.h"

struct ImGuiContext;

namespace SFE::Render::RenderPasses {
	class ImGuiPass : public RenderPass {
	public:
		~ImGuiPass() override;
		void init(SystemsModule::RenderData& renderDataHandle) override;
		// The UI built, on the main thread: the window's input is read there (GLFW's).
		void gather(SystemsModule::RenderData& renderDataHandle) override;
		// The UI built drawn, on the device's thread.
		void render(SystemsModule::RenderData& renderDataHandle, Render::CommandListHandle cmd) override;

	private:
		void ensureContext();

		ImGuiRHI mRenderer;
		ImGuiContext* mContext = nullptr;
		bool mGlfw = false;
		// The fonts' texture made (the first render after the context is).
		bool mFonts = false;
		// A UI built by gather and not drawn yet.
		bool mBuilt = false;
	};
}
