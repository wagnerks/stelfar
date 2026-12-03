#include "ImGuiPass.h"
#include "debugModule/DebugPanels.h"
#include "debugModule/MaterialPreview.h"

#include "backends/imgui_impl_glfw.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/Params.h"
#include "debugModule/imguiDecorator.h"
#include "debugModule/Profiler.h"
#include "imgui.h"
#include "multithreading/Tasks.h"
#include "systemsModule/GraphicsSettingsGui.h"
#include "systemsModule/systems/RenderSystem.h"
#include "windowsModule/Window.h"

#include <GLFW/glfw3.h>

#include <utility>

namespace SFE::Render::RenderPasses {
	namespace {
		// `work` done on the main thread, waited for: GLFW's window is set up and let go of there alone. The main thread
		// runs it while it waits for the device's (DeviceThread::run).
		void onMain(Tasks::Work work) {
			if (Engine::isMainThread()) {
				work();
				return;
			}
			Tasks::runOn(Tasks::Thread::Main, std::move(work), "Debug UI's window").wait();
		}

		// `context` current for the scope, the one before it put back after.
		class ContextScope {
		public:
			explicit ContextScope(ImGuiContext* context) : mRestore(ImGui::GetCurrentContext()) {
				ImGui::SetCurrentContext(context);
			}
			~ContextScope() {
				ImGui::SetCurrentContext(mRestore);
			}
			ContextScope(const ContextScope&) = delete;
			ContextScope& operator=(const ContextScope&) = delete;

		private:
			ImGuiContext* mRestore;
		};
	}

	ImGuiPass::~ImGuiPass() {
		if (mContext) {
			ImGuiContext* restore = ImGui::GetCurrentContext();
			if (restore == mContext) {
				restore = nullptr;
			}
			if (mGlfw) {
				onMain([context = mContext] {
					ContextScope scope(context);
					ImGui_ImplGlfw_Shutdown();
				});
				mGlfw = false;
			}
			ImGui::SetCurrentContext(mContext);
			mRenderer.shutdown();
			ImGui::DestroyContext(mContext);
			mContext = nullptr;
			ImGui::SetCurrentContext(restore);
		}
		else {
			mRenderer.shutdown();
		}
	}

	void ImGuiPass::init(SystemsModule::RenderData&) {
		// The context with the window, the first gather on; the fonts' texture, the first render after it.
		if (auto* rhi = Engine::instance()->rhi()) {
			mRenderer.init(rhi);
		}
	}

	void ImGuiPass::ensureContext() {
		if (mContext) {
			return;
		}
		GLFWwindow* window = Engine::instance()->getMainWindow();
		if (!window) {
			return;
		}
		ImGuiContext* restore = ImGui::GetCurrentContext();
		IMGUI_CHECKVERSION();
		mContext = ImGui::CreateContext();
		ImGui::SetCurrentContext(mContext);
		// A capture must not depend on the window layout the previous run left in imgui.ini.
		if (Engine::instance()->capturingFrame()) {
			ImGui::GetIO().IniFilename = nullptr;
		}
		Debug::applyDefaultImGuiStyle();
		// The fonts laid out here, on the thread that opens the frames: the first NewFrame (gather) comes before the first
		// render, which only puts the atlas's pixels on the GPU. Draws before that take the fonts' set (ImGuiRHI).
		ImGui::GetIO().Fonts->Build();
		ImGui_ImplGlfw_InitForOther(window, true);
		mGlfw = true;
		// The backend's window hook finds its data through the current context, from the first message the window gets:
		// with no other context current, this one stays so. A frame drawn leaves it current too, but a window drawn off
		// screen (a background run) draws none.
		ImGui::SetCurrentContext(restore ? restore : mContext);
	}

	void ImGuiPass::gather(SystemsModule::RenderData&) {
		if (!Engine::instance()->presentToScreen()) {
			return;
		}
		ensureContext();
		if (!mContext) {
			return;
		}
		// Left current after, as ensureContext leaves it: the window's hook finds the context so.
		ImGui::SetCurrentContext(mContext);

		ImGui_ImplGlfw_NewFrame();
		Debug::freezeImGuiForCapture();
		ImGui::NewFrame();
		if (DebugPanels::shown()) {
			ImGui::SetNextWindowSize(ImVec2(380.f, 560.f), ImGuiCond_FirstUseEver);
			ImGui::SetNextWindowSizeConstraints(ImVec2(280.f, 200.f), ImVec2(FLT_MAX, FLT_MAX));
			// The settings as set, not the frame's copy of them: what is changed here reaches the next frame whole.
			auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
			if (ImGui::Begin("Graphics") && renderSystem) {
				SystemsModule::drawGraphicsSettings(renderSystem->graphicsSettings());
			}
			ImGui::End();
			// Every number the engine and the application are tuned by (Params), one listing for both.
			ImGui::SetNextWindowSize(ImVec2(340.f, 170.f), ImGuiCond_FirstUseEver);
			if (ImGui::Begin("Tweaks")) {
				Params::panel();
			}
			ImGui::End();
			// A ball to look a material over on, its maps, relief and tiling set here (Debug::MaterialPreview); folded at first.
			ImGui::SetNextWindowSize(ImVec2(380.f, 420.f), ImGuiCond_FirstUseEver);
			ImGui::SetNextWindowCollapsed(true, ImGuiCond_FirstUseEver);
			if (ImGui::Begin("Material preview")) {
				Debug::MaterialPreview::panel();
			}
			ImGui::End();
			// Whatever windows the application added (DebugPanels), in the order added: the engine has none of its own past
			// the graphics settings, the numbers and the material preview.
			for (const auto& panel : DebugPanels::list()) {
				ImGui::SetNextWindowSize(ImVec2(panel.size.x, panel.size.y), ImGuiCond_FirstUseEver);
				if (ImGui::Begin(panel.title.c_str())) {
					panel.draw();
				}
				ImGui::End();
			}
		}
		Debug::Profiler::drawWindow();
		ImGui::Render();
		mBuilt = true;
	}

	void ImGuiPass::render(SystemsModule::RenderData& renderDataHandle, CommandListHandle cmd) {
		// The frame is built either way (gather), since windows elsewhere call into ImGui every frame and would find no
		// frame open; it just stays out of a still picture, which has to come out the same on both backends and on
		// every run, and these windows show live frame times.
		const bool built = std::exchange(mBuilt, false);
		if (!built || !mContext || !mRenderer.ready() || !Engine::instance()->presentToScreen() || Clocks::stillPicture()) {
			return;
		}
		ContextScope scope(mContext);
		if (!mFonts) {
			mRenderer.createFontsTexture();
			mFonts = true;
		}
		const auto fb = renderDataHandle.frame.framebuffer(FrameId::Final);
		const auto& screen = Engine::instance()->getWindow()->getScreenData();
		mRenderer.render(cmd, ImGui::GetDrawData(), fb, screen.postW, screen.postH);
	}

}
