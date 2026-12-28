#include "ImGuiPass.h"
#include "assetsModule/TextureStreaming.h"
#include "debugModule/DebugPanels.h"
#include "debugModule/MaterialPreview.h"

#include "backends/imgui_impl_glfw.h"
#include "core/Clocks.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "core/EngineConfig.h"
#include "core/FileSystem.h"
#include "core/Params.h"
#include "debugModule/imguiDecorator.h"
#include "debugModule/Profiler.h"
#include "imgui.h"
#include "logsModule/logger.h"
#include "multithreading/Tasks.h"
#include "systemsModule/GraphicsSettingsGui.h"
#include "systemsModule/systems/RenderSystem.h"
#include "windowsModule/Window.h"

#include <GLFW/glfw3.h>

#include <filesystem>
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

	// The letters ImGui's own font has none of (Cyrillic), from the application's font (EngineConfig::debugLettersFont), beside
	// it: what the debug windows show of the application's -- its names -- is in its players' language.
	static void addDebugLetters() {
		const auto& name = Engine::instance()->config().debugLettersFont;
		auto& fonts = *ImGui::GetIO().Fonts;
		if (name.empty()) {
			return;
		}
		const auto path = FileSystem::root() / name;
		if (!std::filesystem::exists(path)) {
			LogsModule::Logger::LOG_ERROR("ImGuiPass: no font %s for the debug windows' letters", name.c_str());
			return;
		}
		if (fonts.Fonts.empty()) {
			fonts.AddFontDefault();
		}
		ImFontConfig letters;
		letters.MergeMode = true;
		static constexpr ImWchar kLetters[] = { 0x0400, 0x04FF, 0x2010, 0x2030, 0x2116, 0x2116, 0 };
		fonts.AddFontFromFileTTF(path.string().c_str(), 13.f, &letters, kLetters);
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
		// Windows dock into each other's tabs when dragged with Shift held, and only then.
		ImGui::GetIO().ConfigFlags |= ImGuiConfigFlags_DockingEnable;
		ImGui::GetIO().ConfigDockingWithShift = true;
		// A window may have more corners to draw than 16 bits count: ImGuiRHI draws each part from where its own begin.
		ImGui::GetIO().BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
		// The engine's own windows in the debug UI's bar, and which of all are open kept with the window layout.
		DebugPanels::add("Engine", "Graphics", [] {
			// The settings as set, not the frame's copy of them: what is changed here reaches the next frame whole.
			if (auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
				SystemsModule::drawGraphicsSettings(renderSystem->graphicsSettings());
			}
		}, { 380.f, 560.f });
		// Every number the engine and the application are tuned by (Params), one listing for both.
		DebugPanels::add("Engine", "Tweaks", [] { Params::panel(); }, { 340.f, 170.f });
		// A ball to look a material over on, its maps, relief and tiling set here (Debug::MaterialPreview).
		DebugPanels::add("Engine", "Material preview", [] { Debug::MaterialPreview::panel(); }, { 380.f, 420.f });
		// The textures read from files on the device, each with its levels there and the models holding it.
		DebugPanels::add("Engine", "Textures", [] { AssetsModule::TextureStreaming::panel(); }, { 720.f, 520.f });
		DebugPanels::keepInIni();
		// The fonts laid out here, on the thread that opens the frames: the first NewFrame (gather) comes before the first
		// render, which only puts the atlas's pixels on the GPU. Draws before that take the fonts' set (ImGuiRHI).
		addDebugLetters();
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
		// The bar and the windows open from it, the engine's and the application's; then the profiler, F2 with or without them.
		DebugPanels::draw();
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
