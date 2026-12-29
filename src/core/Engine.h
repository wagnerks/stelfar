#pragma once

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#include "Core.h"
#include "containersModule/Singleton.h"
#include "rhi/GraphicsBackend.h"
#include "rhi/RenderHardwareInterface.h"
#include "windowsModule/Window.h"

namespace SFE {
	struct EngineConfig;

	class Engine : public Singleton<Engine> {
		friend Singleton;

	public:
		// What this run is (EngineConfig, core/EngineConfig.h): once, before createWindow and initThread. Makes the RHI's
		// object for the backend chosen (Render::configureGraphicsBackend) and names the application's numbers file; a
		// second call is said and changes nothing.
		void init(const EngineConfig& config);
		const EngineConfig& config() const;
		// Whether this run is a deterministic frame capture (EngineConfig::capture): passes must drop anything that differs
		// from one run to the next (FPS counters, timing overlays) so two captures compare pixel for pixel.
		bool capturingFrame() const;

		Render::Window* createWindow(int width, int height, GLFWwindow* window = nullptr, const std::string& title = "Engine", Render::WindowHints hints = {});
		void setWindow(Render::Window* window);
		void destroyWindow();

		void initThread();
		// After every system is made and scheduled: how the tick systems run (EngineConfig), the input, the engine's
		// commands after the application's (a name both have stays the engine's).
		void start();

		void update();

		// The frame's step and its animation clock. On a thread the world is closed to (WorldGuard: the device's, recording a
		// frame) as the frame published them (publishFrame), whatever the next frame has made of them since.
		float getDeltaTime() const;
		// Seconds of animation time: advances by the frame step, and stands still while a frame is captured.
		double animationClock() const;
		int getFPS() const;

		bool isAlive() const;

		GLFWwindow* getMainWindow() const;
		Render::Window* getWindow() const;
		static bool isMainThread();
		static double clockSeconds();

		Render::RenderHardwareInterface* rhi() const { return mRHI; }

		// The graphics device made again on another backend at the start of the next frame (changeBackend): every part
		// that keeps something on it lets all of it go (Render::DeviceLife), the window is made again for the next backend,
		// and every part makes its own again there from the world as it is. For debugging a backend against another in
		// the same run; the backend it is on makes the device anew there, which shows what a part fails to let go of or
		// make again. Any thread; the last asked before a frame wins.
		void askBackend(Render::GraphicsBackend backend);
		// The world taken down and another put together by `build` in its place, between two frames (core/Scenes.h, which
		// asks for it and is what an application uses): what the world has under way finished, every system and entity
		// gone, what files keep of it put back (WorldState), and `build` run as the application's start runs it, the load's
		// bar on the window meanwhile. The window, the device, the assets and the numbers stay. The frame's clock goes on
		// from where it was: the time it took is no frame's step. Main thread, after start.
		void remakeWorld(const std::function<void()>& build);
		// What the last change said: the backends and how long it took, or why it did not change.
		std::string lastBackendChange() const;

		// Whether frames go to the window -- runtime state: RuntimeBridge turns it off while it streams to an editor.
		// The window as it is now -- its sizes, the render's, whether it shows -- kept for the device's thread
		// (Render::DeviceThread), which may not ask GLFW: taken after the window's events and before a frame goes to the
		// device. Main thread.
		void takeSurface();
		// The frame as the device's thread reads it while it records it, the world closed to it (WorldGuard): the window
		// (takeSurface), the engine's clocks and Clocks'. Main thread, once the frame's update is over.
		void publishFrame();

		void setPresentToScreen(bool present) { mPresentToScreen.store(present, std::memory_order_relaxed); }
		bool presentToScreen() const { return mPresentToScreen.load(std::memory_order_relaxed); }

	protected:
		Engine();
		~Engine() override;

	private:
		// Singleton's own, for instance(); the engine's is init(config).
		using Singleton::init;

		void updateDelta();
		bool checkNeedClose();
		// The move askBackend asked for, done: main thread, at the start of a frame.
		void changeBackend(Render::GraphicsBackend next);
		void addRuntimeCommands();
		// The device back on this thread, what was queued for it done, OpenGL's context with it; the same with the GPU idle
		// besides; and on a thread of its own again (Render::DeviceThread). Main thread.
		void takeDevice();
		void finishDevice();
		void giveDevice();
		// A world just built, ready to run: the load's bar off, the tick systems as the run steps them, the window's input
		// to the listeners there are, the engine's commands after the application's.
		void worldBuilt();

		// Seconds, as a double: a float clock an hour in steps a quarter of a millisecond, and the frame times with it.
		double mLastFrame = 0.0;
		// The main thread's to write (updateDelta), any thread's to read: a tick system asks for the clock as it steps.
		std::atomic<float> mDeltaTime{ 0.f };
		// The last few frames' real durations, which the step is the mean of; see updateDelta.
		std::array<float, 8> mRecentDeltas{};
		size_t mRecentCount = 0;
		size_t mRecentNext = 0;
		std::atomic<double> mAnimationClock{ 0.0 };
		float mFramesTimer = 0.f;
		int mFramesCounter = 0;
		std::atomic<int> mFPS{ 0 };


		bool mAlive = false;
		// Set on the main thread, read on the device's.
		std::atomic<bool> mPresentToScreen{ false };
		// What init(config) was given; a default one until then.
		std::unique_ptr<EngineConfig> mConfig;

		CoreModule::Core mCore;
		
		Render::Window* mWindow = nullptr;
		inline static std::thread::id mMainThreadID;

		// The RHI asks its host for the window and the present flags instead of reaching for this
		// singleton. This is the engine answering; a test answers with its own stub.
		class RhiHostAdapter final : public Render::RhiHost {
		public:
			explicit RhiHostAdapter(Engine* engine) : mEngine(engine) {}
			// The window as the main thread last took it (Engine::takeSurface) on any other thread; as it is on the main one.
			Render::RhiSurface surface() const override;
			// The window asked now: the main thread only (GLFW's).
			Render::RhiSurface liveSurface() const;
			bool presentToScreen() const override { return mEngine->presentToScreen(); }
			std::string loadShaderSource(std::string_view path) const override;
			std::filesystem::path shaderCacheDir() const override;
			void onShaderCompile(std::string_view name, bool finished) const override;
			void sideBySide(size_t count, const std::function<void(size_t)>& f) const override;
		private:
			Engine* mEngine = nullptr;
		};
		RhiHostAdapter mRhiHost{ this };

		Render::RenderHardwareInterface* mRHI = nullptr;
	};
}

