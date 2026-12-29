#include "Engine.h"
#include "core/AllocationTrace.h"
#include "core/BinaryCache.h"
#include "core/LoadTrace.h"
#include "renderModule/WhileUsed.h"
#include "renderModule/LoadBar.h"

#include <algorithm>
#include <chrono>
#include <functional>
#include <deque>
#include <mutex>
#include <optional>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include <GLFW/glfw3.h>
#include <json/writer.h>

#include "Clocks.h"
#include "Core.h"
#include "EngineConfig.h"
#include "Input.h"
#include "InputHandler.h"
#include "KeyNames.h"
#include "Pacing.h"
#include "Params.h"
#include "Pending.h"
#include "Scenes.h"
#include "WorldState.h"
#include "assetsModule/shaderModule/ShaderBase.h"
#include "assetsModule/shaderModule/ShaderReloads.h"
#include "logsModule/logger.h"
#include "debugModule/MaterialPreview.h"
#include "hotPatchModule/HotPatch.h"
#include "runtimeBridge/RuntimeBridge.h"
#include "core/ECSHandler.h"
#include "componentsModule/CameraComponent.h"
#include "componentsModule/DebugDataComponent.h"
#include "componentsModule/TransformComponent.h"
#include "systemsModule/HeardRecorder.h"
#include "systemsModule/systems/CameraSystem.h"
#include "systemsModule/systems/RenderSystem.h"
#include "windowsModule/Window.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/TextureStreaming.h"
#include "assetsModule/modelModule/MeshStreaming.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "assetsModule/modelModule/ModelLoader.h"
#include "assetsModule/modelModule/SurfaceBake.h"
#include "renderModule/DrawCensus.h"
#include "core/FileSystem.h"
#include "propertiesModule/ModelBinding.h"
#include "propertiesModule/PropertiesSystem.h"
#include "multithreading/Tasks.h"
#include "multithreading/ThreadRank.h"
#include "rhi/GraphicsBackend.h"
#include "rhi/RhiLog.h"
#include "rhi/RhiFactory.h"
#include "rhi/RhiSwitch.h"
#include "renderModule/DeviceLife.h"
#include "renderModule/TextRenderer.h"
#include "renderModule/Decals.h"
#include "renderModule/FrameCapture.h"
#include "renderModule/VideoRecorder.h"
#include "renderModule/DebugView.h"
#include "renderModule/PixelCost.h"
#include "renderModule/RenderResources.h"
#include "renderModule/DeviceThread.h"
#include "debugModule/LongFrameSampler.h"
#include "debugModule/Profiler.h"
#include "debugModule/DebugPanels.h"
#include <imgui.h>

namespace SFE {
	using Render::activeGraphicsBackend;
	using Render::graphicsBackendName;
	using Render::GraphicsBackend;

	namespace {
		// The display last put on the screen (Engine::update), to tell a new one by.

		// The frame limit of the one engine a process has (Engine::instance): set by start(), waited out at the end of
		// every update (core/Pacing.h).
		FramePacer gPacer;
		int gPacedFps = 0;

		// The window as the device sees it from its own thread: taken by the main thread each frame, after the window's
		// events, since what the window is (GLFW's) is asked on the main thread only. The main thread itself asks the
		// window as it is.
		std::mutex gSurfaceMutex;
		Render::RhiSurface gSurface;
		bool gSurfaceTaken = false;

		// The backend asked for (Engine::askBackend), taken at the start of the next frame, and what the last move said.
		std::mutex gBackendMutex;
		std::optional<GraphicsBackend> gBackendAsked;
		std::string gBackendChange;

		// A window title naming the backend it was made on names the one in use.
		std::string titleOn(std::string title, const GraphicsBackend now) {
			for (const auto backend : { GraphicsBackend::OpenGL, GraphicsBackend::Vulkan, GraphicsBackend::D3D11, GraphicsBackend::D3D12 }) {
				const std::string name = graphicsBackendName(backend);
				if (const auto at = title.find(name); at != std::string::npos) {
					title.replace(at, name.size(), graphicsBackendName(now));
					break;
				}
			}
			return title;
		}
	}

	// Seconds since the first call. Not glfwGetTime: the None backend never initialises GLFW.
	double Engine::clockSeconds() {
		static const auto start = std::chrono::steady_clock::now();
		return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
	}

	void Engine::setWindow(Render::Window* window) {
		if (mWindow) {
			delete mWindow;
		}
		mWindow = window;
		if (mWindow) {
			checkNeedClose();
		}
	}

	namespace {
		// The device's errors as they came (the RHI's own and the validation layers'), counted and the latest kept, for
		// what checks a run of the device's changes from outside (the bridge's backend {"errors"}).
		struct RhiErrors {
			std::mutex mutex;
			uint64_t count = 0;
			std::deque<std::string> latest;
			void add(const char* message) {
				std::lock_guard lock(mutex);
				++count;
				// One a line where they are read out: a message's own lines joined.
				std::string line(message);
				std::replace(line.begin(), line.end(), '\n', ' ');
				latest.emplace_back(std::move(line));
				if (latest.size() > 1024) {
					latest.pop_front();
				}
			}
		};
		RhiErrors& rhiErrors() {
			static auto* errors = new RhiErrors;
			return *errors;
		}
	}

	void Engine::init(const EngineConfig& config) {
		if (mRHI) {
			LogsModule::Logger::LOG_ERROR("Engine::init: once only");
			return;
		}
		*mConfig = config;
		// This thread is the main one from here on, the window's and, till the device's own starts, the device's: work asked
		// of the device before initThread runs right here (DeviceThread::run). Told no sooner than in initThread, it was
		// queued for a thread nobody was yet and waited for without end: a display put on the window before the start.
		mMainThreadID = std::this_thread::get_id();
		// What the workers queue for the main thread (Tasks::runOn), run where it waits and between frames.
		Tasks::become(Tasks::Thread::Main);
		Params::setFile(config.numbersFile);
		Render::setRhiLogSink([](const Render::RhiLogLevel level, const char* message) {
			if (level == Render::RhiLogLevel::Error || level == Render::RhiLogLevel::Fatal) {
				rhiErrors().add(message);
			}
			switch (level) {
			case Render::RhiLogLevel::Info: LogsModule::Logger::LOG_INFO("%s", message); break;
			case Render::RhiLogLevel::Warning: LogsModule::Logger::LOG_WARNING("%s", message); break;
			case Render::RhiLogLevel::Error: LogsModule::Logger::LOG_ERROR("%s", message); break;
			case Render::RhiLogLevel::Fatal: LogsModule::Logger::LOG_FATAL(false, "%s", message); break;
			}
		});
		// The backend's device behind a front that can move it to another while the engine runs (askBackend): whoever keeps
		// the RHI keeps the front.
		mRHI = new Render::RhiSwitch(Render::createRhi(activeGraphicsBackend()), &mRhiHost);
		LogsModule::Logger::LOG_INFO("Engine backend: %s", graphicsBackendName(activeGraphicsBackend()));
		HotPatch::configure({ config.hotPatchBuild });
	}

	const EngineConfig& Engine::config() const {
		return *mConfig;
	}

	bool Engine::capturingFrame() const {
		return mConfig->capture.enabled;
	}

	void Engine::initThread() {
		if (!mWindow) {
			SFE::LogsModule::Logger::LOG_FATAL(false, "Try to initialize thread without a window, forgot to call createWindow?");
			return;
		}
		if (!mRHI) {
			SFE::LogsModule::Logger::LOG_FATAL(false, "Engine::init(config) before initThread");
			return;
		}

		Debug::Profiler::nameThread("Main");
		Tasks::rankAs(Tasks::Rank::Frame);
		// On this thread, the one it samples.
		if (const char* samplesPath = std::getenv("LONG_FRAME_SAMPLES")) {
			Debug::LongFrameSampler::start(samplesPath);
		}
		// The numbers the engine and the application are tuned by, as the application's numbers file has them
		// (EngineConfig::numbersFile; none named, none read), before any system or pass is made: what reads a number once,
		// as it is made, gets the file's. The debug view first, so --debug-term's value is taken now.
		Render::debugView();
		Params::load();
		// The keys and buttons each action is given by (EngineConfig::controlsFile), before anything hears one.
		if (!mConfig->controlsFile.empty()) {
			Input::readFile(mConfig->controlsFile);
		}
		if (activeGraphicsBackend() == GraphicsBackend::OpenGL) {
			glfwMakeContextCurrent(mWindow->getWindow());
		}
		if (mRHI) {
			LoadTrace::Step step("graphics device");
			// None in its place where it did not start (RhiSwitch::init): the engine goes on drawing nothing, and closes.
			const GraphicsBackend wanted = activeGraphicsBackend();
			if (!mRHI->init()) {
				LogsModule::Logger::LOG_ERROR("graphics device: no device on %s could be made; the application closes",
					graphicsBackendName(wanted));
				if (mWindow) {
					mWindow->setShouldClose(true);
				}
			}
			else {
				// The rest of the load shown on the window as it goes, till start() hands the window to the renderer.
				Render::LoadBar::start();
			}
		}
		mCore.init();

		SFE::LogsModule::Logger::LOG_INFO("engine thread initialized");
	}

	void Engine::worldBuilt() {
		// The load's bar off the window, its picture let go of, before the device goes to its own thread.
		Render::LoadBar::stop();
		// Settled at the first update, for every tick system whenever it was added: stepped from the frame for a fixed step
		// or a capture, each on a thread of its own in real time.
		ECSHandler::systemManager().setStepTickSystems(!realTime(*mConfig));
		// After every system: the window's input goes to the observers they are.
		CoreModule::InputHandler::init(mWindow);
		addRuntimeCommands();
	}

	void Engine::takeDevice() {
		if (Render::DeviceThread::running()) {
			const bool context = mWindow && mWindow->getWindow() && activeGraphicsBackend() == GraphicsBackend::OpenGL;
			Render::DeviceThread::stop([context] {
				if (context) {
					glfwMakeContextCurrent(nullptr);
				}
			});
		}
		if (mWindow && mWindow->getWindow() && activeGraphicsBackend() == GraphicsBackend::OpenGL) {
			glfwMakeContextCurrent(mWindow->getWindow());
		}
	}

	void Engine::finishDevice() {
		if (Render::DeviceThread::running()) {
			Render::DeviceThread::run([this] {
				if (mRHI) {
					mRHI->waitIdle();
				}
			}, "Device idle");
		}
		takeDevice();
		if (mRHI) {
			mRHI->waitIdle();
		}
	}

	void Engine::giveDevice() {
		GLFWwindow* context = activeGraphicsBackend() == GraphicsBackend::OpenGL && mWindow ? mWindow->getWindow() : nullptr;
		if (context) {
			glfwMakeContextCurrent(nullptr);
		}
		Render::DeviceThread::start([context] {
			if (context) {
				glfwMakeContextCurrent(context);
			}
		});
	}

	void Engine::remakeWorld(const std::function<void()>& build) {
		// What the world has under way done with while all of it is there: the frame the device records, the workers' tasks and
		// what those queue for this thread.
		Tasks::waitIdle();
		finishDevice();
		mCore.endWorld();
		Tasks::waitIdle();
		WorldState::reset();
		if (mRHI) {
			// The window's picture was the renderer's that went. What that world had on the device goes as the bar's frames
			// begin, before the next one's is made.
			mRHI->setPresentBlitSource({}, {});
		}
		// The names of the world that went are taken by the next one's.
		RuntimeBridge::RuntimeBridge::instance()->renewCommands();
		mCore.beginWorld();
		Render::LoadBar::start();
		build();
		worldBuilt();
		giveDevice();
		// The next frame's step from here, its mean of its own frames.
		if (realTime(*mConfig)) {
			mLastFrame = clockSeconds();
		}
		mRecentCount = 0;
		mRecentNext = 0;
	}

	void Engine::start() {
		worldBuilt();
		const bool wallClock = realTime(*mConfig);
		// The backend the device is on, changed to another from here or made anew on it (askBackend), and what the last
		// change said.
		DebugPanels::add("Engine", "Backend", [this] {
			ImGui::Text("On %s", graphicsBackendName(activeGraphicsBackend()));
			for (const auto backend : { GraphicsBackend::Vulkan, GraphicsBackend::D3D12, GraphicsBackend::D3D11, GraphicsBackend::OpenGL }) {
				if (ImGui::RadioButton(graphicsBackendName(backend), backend == activeGraphicsBackend()) && backend != activeGraphicsBackend()) {
					askBackend(backend);
				}
			}
			if (ImGui::Button("Make the device anew")) {
				askBackend(activeGraphicsBackend());
			}
			const std::string last = lastBackendChange();
			if (!last.empty()) {
				ImGui::TextWrapped("Last change: %s", last.c_str());
			}
		}, { 320.f, 190.f });
		DebugPanels::add("Scene", "Scenes", [] { Scenes::drawPanel(); }, { 380.f, 520.f });
		if (activeGraphicsBackend() == GraphicsBackend::OpenGL) {
			glfwSwapInterval(0);
		}
		// The device goes to a thread of its own from here (renderModule/DeviceThread.h): the load before used it from this
		// one. OpenGL's context goes with it, current on one thread at a time.
		takeSurface();
		giveDevice();
		SFE::LogsModule::Logger::LOG_INFO("engine started (%s backend)",
			graphicsBackendName(activeGraphicsBackend()));
		// The frame limit from here: maxFps while the step is the wall clock's, none under a fixed step or a capture
		// (pacedFps). A run in real time waits on the clock -- its frames for the limit, its tick threads for their ticks,
		// whatever the limit -- so it has the OS's timer asked for naps of a millisecond, before the first update makes the
		// tick threads; a stepped run waits on no clock and asks for nothing.
		if (wallClock) {
			askFineNaps();
		}
		// The load has marked by now what it read of the cache.
		static const float& kUnusedDays = Params::value("Cache", "unusedDays", 7.f, { "What the runs keep between them (the cache) and "
			"none has read for this many days is taken away at a start; 0 keeps it all", 0.f, 365.f });
		if (wallClock && kUnusedDays > 0.f) {
			Tasks::run([days = kUnusedDays] {
				if (const auto bytes = BinaryCache::dropUnused(days)) {
					LogsModule::Logger::LOG_INFO("cache: %.1f MB unused for %.0f days taken away", static_cast<double>(bytes) / 1048576.0, days);
				}
			}, Tasks::Priority::Background, "Unused cache taken away");
		}
		gPacer.start(gPacedFps = pacedFps(*mConfig));
	}


	Render::Window* Engine::createWindow(int width, int height, GLFWwindow* window, const std::string& title, Render::WindowHints hints) {
		// None draws nothing; and Vulkan, on a machine with no display (GLFW does not start there), draws to a surface shown
		// nowhere: its picture is seen by what asks for it, a screenshot or a capture.
		const auto backend = activeGraphicsBackend();
		if (backend == GraphicsBackend::None || (backend == GraphicsBackend::Vulkan && !glfwInit())) {
			setWindow(new Render::Window(width, height, title));
			return mWindow;
		}
		// Every backend but OpenGL makes its own surface or swapchain: the window must not have a GL context.
		if (activeGraphicsBackend() != GraphicsBackend::OpenGL) {
			hints.ints[Render::CLIENT_API] = GLFW_NO_API;
		}
		setWindow(new Render::Window(width, height, title, window, hints));

		return mWindow;
	}

	void Engine::destroyWindow() {
		delete mWindow;
		mWindow = nullptr;
	}

	// The engine's commands (RuntimeBridge): files edited while it runs taken up when asked -- by a panel's button, or a
	// command sent from outside -- rather than on a restart, and the picture as it is. Each runs at the start of a frame
	// (RuntimeBridge::runQueued).
	void Engine::addRuntimeCommands() {
		auto* bridge = RuntimeBridge::RuntimeBridge::instance();
		bridge->addCommand("profile",
			"Where the frame's time goes (Debug::Profiler; F2 shows it in the game), over the last {\"frames\"} frames, all that "
			"are kept (600) if left out, as JSON: the frame, the main thread's waits, the GPU, what holds the frame back (the "
			"GPU, the CPU or the fps limit), each zone of the CPU's work by thread, each render pass on the GPU, the hitches (frames "
			"half as long again as the middle one, and the zones that ran long in the longest). {\"file\": path} writes it "
			"there as text too, beside the game unless absolute; {\"on\": false} stops recording zones, true starts it again; "
			"{\"window\": true | false} opens or closes the window; {\"shaders\": true} times the GPU by the pipelines drawn "
			"in each pass too, with a timestamp at each change of one (RenderHardwareInterface::gpuShaderMarks), and each "
			"shadow cascade by what it draws (its kinds of the scene's casters, each pass's own) -- from the next frame on: "
			"the frames the answer sums were drawn before, so ask again once enough are drawn with it.",
			[this](const Json::Value& args) {
				const bool given = args.isObject();
				const int frames = given ? args.get("frames", 0).asInt() : 0;
				if (given && args.isMember("on")) {
					Debug::Profiler::gOn.store(args["on"].asBool(), std::memory_order_relaxed);
				}
				if (given && args.isMember("window")) {
					Debug::Profiler::showWindow(args["window"].asBool());
				}
				if (given && args.isMember("shaders") && mRHI) {
					mRHI->setGpuShaderMarks(args["shaders"].asBool());
				}
				if (given && args.isMember("file") && !Debug::Profiler::writeSummary(args["file"].asString(), frames)) {
					return "not written: " + args["file"].asString();
				}
				return Debug::Profiler::summaryJson(frames);
			});
		bridge->addCommand("pending",
			"What is still loaded or made for the picture as the views want it (SFE::Pending), as JSON: \"left\", each part's "
			"count of what it has still to do (textures' levels on their way, impostors to make, far cells to build, the sky to "
			"bake, chunks of scattered things to place, a game's own); \"quiet\", the frames in a row, to the last, no part had "
			"any left; \"frame\", the frames counted since the start. A check moved somewhere waits for \"quiet\" before it "
			"times the frame or takes its picture, and times as many frames on as \"frame\" counts; it holds the hour and the "
			"weather, or the sky is baked again as they go by.",
			[](const Json::Value&) { return Pending::json(); });
		bridge->addCommand("display",
			"The display as the Graphics panel sets it, for this run only (display.json is left as it is): {\"mode\": "
			"\"windowed\" | \"borderless\" | \"fullscreen\", \"width\", \"height\", \"scale\" (the share of it drawn), \"frameInfo\"}, "
			"what is left out kept. "
			"Put on the screen at the start of the next frame.",
			[this](const Json::Value& args) {
				const auto& screen = mWindow->getScreenData();
				auto settings = mWindow->display() ? *mWindow->display()
					: Render::DisplaySettings{ .width = screen.renderW, .height = screen.renderH };
				mWindow->setDisplay(Render::displayFromJson(args, settings));
				settings = *mWindow->display();
				return std::string(Render::kDisplayModeNames[static_cast<size_t>(settings.mode)]) + " "
					+ std::to_string(settings.width) + "x" + std::to_string(settings.height)
					+ " drawn at " + std::to_string(settings.scale)
					+ (settings.frameInfo ? ", frame info shown" : ", frame info hidden");
			});
		// A video of what is drawn, for a check to be seen moving (Render::VideoRecorder): the frames as screenshot reads
		// them, at the game's real speed, H.264 in an MP4.
		bridge->addCommand("record",
			"A video of what is drawn, H.264 in an MP4 (Render::VideoRecorder): {\"path\": \"video.mp4\", \"seconds\": 5, \"fps\": 30, "
			"\"scale\": 0.5, \"kbps\": 4000} starts one (the path under the content root unless absolute; scale of the drawn "
			"picture's size); {\"stop\": true} ends it early, keeping what it has; {} says how far it is or how the last one ended "
			"(\"written: <path>, ...\" once it is whole).",
			[](const Json::Value& args) -> std::string {
				auto& recorder = Render::VideoRecorder::instance();
				if (!args.isObject() || args.empty()) {
					return recorder.status();
				}
				if (args.get("stop", false).asBool()) {
					return recorder.stop();
				}
				Render::VideoRecorder::Options options;
				options.path = args.get("path", options.path).asString();
				options.seconds = args.get("seconds", options.seconds).asFloat();
				options.fps = args.get("fps", options.fps).asFloat();
				options.scale = args.get("scale", options.scale).asFloat();
				options.kbps = args.get("kbps", options.kbps).asUInt();
				return recorder.start(options);
			});
		bridge->addCommand("heard", SystemsModule::HeardRecorder::commandHelp(), [](const Json::Value& args) { return SystemsModule::HeardRecorder::command(args); });
		bridge->addCommand("decal", Render::Decals::commandHelp(), [](const Json::Value& args) { return Render::Decals::instance().command(args); });
		bridge->addCommand("materialPreview", Debug::MaterialPreview::commandHelp(), [](const Json::Value& args) { return Debug::MaterialPreview::command(args); });
		bridge->addCommand("hotPatch", HotPatch::commandHelp(), [](const Json::Value& args) { return HotPatch::command(args); });
		bridge->addCommand("screenshot", "The last frame as a PNG: {\"path\": ...}, under the content root unless absolute.",
			[](const Json::Value& args) {
				const auto path = args.isObject() ? args.get("path", "screenshot.png").asString() : std::string("screenshot.png");
				return Render::captureFrameToPng(path) ? "written to " + path : "not written: " + path;
			});
		bridge->addCommand("allocations", AllocationTrace::commandHelp(), [](const Json::Value& args) { return AllocationTrace::command(args); });
		// What the renderer holds, for a check that turning its passes on and off gives back what it took: the numbers of
		// the overlay's memory line and of the passes' own targets, read by a script.
		bridge->addCommand("passes",
			"The renderer's passes as JSON: \"passes\", each entry of its list in draw order and whether its pass exists now "
			"(\"made\"; PassEntry::on); \"memory\", what the RHI holds on the device by kind, MiB (targets, depth, textures, "
			"meshes, buffers; \"host\", buffers in the computer's own memory; \"reserved\", what the backend has taken from the "
			"driver for them all, 0 not known); \"buffers\", the buffers by name, the largest first (\"where\": mesh, device, host); "
			"\"scene\", how far the entities' ids go and how many copies are placed with none; \"held\", the screen targets the passes hold by name (Render::Resources), with how many hold "
			"each and its MiB, and \"heldMiB\" their sum. {\"textures\": true}: \"textures\" too, every one by name (\"what\": "
			"target, depth, sampled).",
			[this](const Json::Value& args) -> std::string {
				auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>();
				if (!renderSystem) {
					return "no renderer";
				}
				constexpr double kMiB = 1024.0 * 1024.0;
				Json::Value out;
				auto& passes = out["passes"];
				passes = Json::arrayValue;
				for (const auto& name : renderSystem->renderPassNames()) {
					Json::Value pass;
					pass["name"] = name;
					pass["made"] = renderSystem->passOn(name);
					passes.append(pass);
				}
				if (mRHI) {
					Render::RenderHardwareInterface::GpuMemory memory;
					std::vector<Render::RenderHardwareInterface::BufferGroup> buffers;
					std::vector<Render::RenderHardwareInterface::TextureGroup> textures;
					std::vector<Render::RenderHardwareInterface::DriverGroup> driver;
					Render::DeviceThread::run([&] {
						memory = mRHI->gpuMemory();
						buffers = mRHI->bufferGroups();
						textures = mRHI->textureGroups();
						driver = mRHI->driverGroups();
					}, "Device memory");
					auto& kinds = out["memory"];
					kinds["targets"] = static_cast<double>(memory.targets) / kMiB;
					kinds["depth"] = static_cast<double>(memory.depth) / kMiB;
					kinds["textures"] = static_cast<double>(memory.textures) / kMiB;
					kinds["meshes"] = static_cast<double>(memory.meshes) / kMiB;
					kinds["buffers"] = static_cast<double>(memory.buffers) / kMiB;
					kinds["host"] = static_cast<double>(memory.host) / kMiB;
					kinds["reserved"] = static_cast<double>(memory.reserved) / kMiB;
					kinds["device"] = static_cast<double>(memory.device) / kMiB;
					kinds["taken"] = static_cast<double>(memory.taken) / kMiB;
					kinds["takenHost"] = static_cast<double>(memory.takenHost) / kMiB;
					for (const auto& group : driver) {
						Json::Value one;
						one["name"] = group.what;
						one["where"] = group.host ? "host" : "device";
						one["count"] = group.count;
						one["mib"] = static_cast<double>(group.bytes) / kMiB;
						out["driver"].append(one);
					}
					auto& named = out["buffers"];
					named = Json::arrayValue;
					for (const auto& group : buffers) {
						Json::Value one;
						one["name"] = group.name;
						one["where"] = group.role == Render::RenderHardwareInterface::BufferRole::Host ? "host"
							: group.role == Render::RenderHardwareInterface::BufferRole::Mesh ? "mesh" : "device";
						one["count"] = group.count;
						one["mib"] = static_cast<double>(group.bytes) / kMiB;
						one["kept"] = group.kept;
						named.append(one);
					}
					if (args.isObject() && args.get("textures", false).asBool()) {
						using Role = Render::RenderHardwareInterface::TextureRole;
						auto& pictures = out["textures"];
						pictures = Json::arrayValue;
						for (const auto& group : textures) {
							Json::Value one;
							one["name"] = group.name;
							one["what"] = group.role == Role::Target ? "target" : group.role == Role::Depth ? "depth" : "sampled";
							one["count"] = group.count;
							one["mib"] = static_cast<double>(group.bytes) / kMiB;
							one["kept"] = group.kept;
							pictures.append(one);
						}
					}
				}
				// The tables by entity are as long as the largest id: how many stand in them beside it.
				auto& scene = out["scene"];
				scene["ids"] = static_cast<Json::Int64>(renderSystem->scene().maxEntity()) + 1;
				scene["placed"] = static_cast<Json::Int64>(renderSystem->scene().placedCount());
				auto& held = out["held"];
				held = Json::arrayValue;
				uint64_t heldBytes = 0;
				for (const auto& target : renderSystem->resources().held()) {
					Json::Value one;
					one["name"] = target.name;
					one["holders"] = static_cast<Json::Int64>(target.holders);
					one["mib"] = static_cast<double>(target.bytes) / kMiB;
					held.append(one);
					heldBytes += target.bytes;
				}
				out["heldMiB"] = static_cast<double>(heldBytes) / kMiB;
				auto& whileUsed = out["whileUsed"];
				whileUsed = Json::arrayValue;
				for (const auto& kept : Render::IdleKept::all()) {
					Json::Value one;
					one["name"] = kept.name;
					one["made"] = kept.made;
					one["count"] = kept.count;
					if (kept.made) {
						one["idle"] = kept.idle;
					}
					whileUsed.append(one);
				}
				Json::StreamWriterBuilder writer;
				writer["indentation"] = "";
				writer["precision"] = 3;
				writer["precisionType"] = "decimal";
				return Json::writeString(writer, out);
			});
		bridge->addCommand("textures", AssetsModule::TextureStreaming::commandHelp(),
			[](const Json::Value& args) { return AssetsModule::TextureStreaming::command(args); });
		bridge->addCommand("pixelCost",
			"What each pixel's fragment shaders cost, as heat over the picture (Render::PixelCost; OpenGL only): {\"on\": true | "
			"false, \"only\": a part of a shader's path (\"\" all), \"least\", \"most\": the cycles shown coldest and hottest}, "
			"what is left out kept; {} says what it does. The shaders are read again where what is timed changes.",
			[](const Json::Value& args) -> std::string {
				auto wanted = Render::pixelCostWanted();
				if (args.isObject() && !args.empty()) {
					wanted.on = args.get("on", wanted.on).asBool();
					wanted.only = args.get("only", wanted.only).asString();
					wanted.least = (std::max)(1.f, args.get("least", wanted.least).asFloat());
					wanted.most = (std::max)(wanted.least * 2.f, args.get("most", wanted.most).asFloat());
					Render::askPixelCost(wanted);
				}
				return std::string(wanted.on ? "on" : "off") + (wanted.only.empty() ? ", every fragment shader" : ", shaders with \"" + wanted.only + "\" in their path")
					+ ", " + std::to_string(static_cast<long long>(wanted.least)) + ".." + std::to_string(static_cast<long long>(wanted.most)) + " cycles";
			});
		bridge->addCommand("backend",
			"The graphics device changed to another backend in this run, for debugging one against another: {\"name\": "
			"\"vulkan\" | \"d3d12\" | \"d3d11\" | \"opengl\"} changes it at the start of the next frame -- every part "
			"that keeps something on the device lets it all go, the window is made again for the next backend, and every "
			"part makes its own again there from the world as it is; the backend in use makes the device anew on it. With "
			"no name: the backend in use, how many things it holds on the device, the device's errors so far (its own and the "
			"validation layers'), and what the last change said (how long it took, or why not and what was left). "
			"{\"errors\": n}: the latest n of those errors (1024 kept), one a line. {\"held\": true}: every thing on the device, "
			"one a line, as \"kind name\" with the part that made it. {\"parts\": true}: each part made again at a change, one a "
			"line: what its letting go and its making again took at the last change, in seconds and the process's private MiB "
			"each left behind, and that memory summed over every change.",
			[this](const Json::Value& args) {
				const std::string name = args.isObject() ? args.get("name", "").asString() : std::string();
				if (args.isObject() && args.get("parts", false).asBool()) {
					std::string text;
					char line[512];
					constexpr double kMiB = 1024.0 * 1024.0;
					for (const auto& cost : Render::DeviceLife::costs()) {
						std::snprintf(line, sizeof(line), "%s: let go %.3f s %+.1f MiB, made %.3f s %+.1f MiB; %+.1f MiB over %u changes\n",
							cost.name.c_str(), cost.endSeconds, cost.endBytes / kMiB, cost.beginSeconds, cost.beginBytes / kMiB,
							cost.bytesSoFar / kMiB, cost.changes);
						text += line;
					}
					return text;
				}
				if (args.isObject() && args.get("held", false).asBool()) {
					std::string text;
					for (const auto& one : static_cast<Render::RhiSwitch*>(mRHI)->live()) {
						text += one + "\n";
					}
					return text;
				}
				if (args.isObject() && args.isMember("errors")) {
					auto& errors = rhiErrors();
					std::lock_guard lock(errors.mutex);
					const size_t most = (std::min)(errors.latest.size(), static_cast<size_t>((std::max)(0, args["errors"].asInt())));
					std::string text = std::to_string(errors.count) + " errors";
					for (size_t i = errors.latest.size() - most; i < errors.latest.size(); ++i) {
						text += "\n" + errors.latest[i];
					}
					return text;
				}
				if (name.empty()) {
					return std::string("on ") + graphicsBackendName(activeGraphicsBackend()) + ", "
						+ std::to_string(static_cast<Render::RhiSwitch*>(mRHI)->liveCount()) + " things on the device, "
						+ [] { auto& errors = rhiErrors(); std::lock_guard lock(errors.mutex); return std::to_string(errors.count); }()
						+ " device errors; last change: "
						+ (lastBackendChange().empty() ? std::string("none") : lastBackendChange());
				}
				const auto backend = Render::graphicsBackendNamed(name);
				if (!backend || *backend == GraphicsBackend::None) {
					return "no backend named " + name + " to change to";
				}
				askBackend(*backend);
				return std::string("changing from ") + graphicsBackendName(activeGraphicsBackend()) + " to " + graphicsBackendName(*backend)
					+ " at the next frame";
			});
		bridge->addCommand("reloadShaders",
			"Every shader read again from its file, and what changed compiled again. One that does not compile keeps the "
			"old one, and the log says why.",
			[this](const Json::Value&) {
				size_t made = 0;
				if (mRHI) {
					Render::DeviceThread::run([this, &made] { made = mRHI->reloadShaders(); }, "Shaders reloaded");
				}
				ShaderModule::countShaderReload();
				return std::to_string(made) + " shaders compiled again";
			});
		bridge->addCommand("reloadModels",
			"Every model whose file was written since it was read, read again, and what was made from it bound to it again. "
			"{\"path\": ...} for one model, changed or not.",
			[](const Json::Value& args) {
				std::vector<std::string> paths;
				if (args.isObject() && args.isMember("path")) {
					paths.push_back(args["path"].asString());
				}
				else {
					for (const auto* model : AssetsModule::AssetsManager::instance()->changedOnDisk<AssetsModule::Model>()) {
						paths.push_back(model->assetPath);
					}
				}
				std::string said;
				for (const auto& path : paths) {
					const int entities = PropertiesModule::ModelBinding::reload(path);
					said += (said.empty() ? "" : "; ") + path + (entities < 0 ? " did not read" : ": " + std::to_string(entities) + " entities");
				}
				return paths.empty() ? std::string("no model has changed") : said;
			});
		bridge->addCommand("meshLods",
			"A model's meshes as they are drawn, each level of detail's triangles and how far it strays from the full mesh "
			"(MeshLod, a share of its extent), after a slash the widest piece it has none of left (Mesh::lodLost), the same "
			"share: {\"path\": model}.",
			[](const Json::Value& args) -> std::string {
				auto* model = args.isObject() ? AssetsModule::ModelLoader::instance()->load(args["path"].asString()) : nullptr;
				if (!model || model->getLODs()->empty()) {
					return "give {\"path\": a model}";
				}
				std::string said;
				auto* meshes = MeshVaoRegistry::instance();
				for (auto* meshObject : model->getLODs()->front().meshes) {
					const auto& data = meshes->get(&meshObject->mesh);
					const auto table = meshes->meshTable(data.meshId);
					said += said.empty() ? "" : "; ";
					for (uint32_t level = 0; level < data.lodCount && level < table.size(); ++level) {
						char line[48];
						std::snprintf(line, sizeof(line), "%s%u", level ? " " : "", table[level].indexCount / 3);
						said += line;
						if (level) {
							std::snprintf(line, sizeof(line), "@%.4f", table[0].lodErrors[level - 1]);
							said += line;
							std::snprintf(line, sizeof(line), table[0].lodLost[level - 1] > 0.f ? "/%.4f" : "", table[0].lodLost[level - 1]);
							said += line;
						}
					}
				}
				return said;
			});
		bridge->addCommand("geometry",
			"The mesh pool (MeshVaoRegistry): every mesh's levels of detail, as they would take the device held whole. A "
			"chain (a mesh with its levels) keeps its vertices once, every level an index list over them: by level the "
			"meshes, triangles and bytes of their indices (four a corner), the vertices and their bytes (a vertex's "
			"streams) on the first level; the skinned and the clustered among them; the chains by what each takes, the "
			"largest and how many hold what share of the whole; and what the chains would take kept at their coarsest level "
			"alone, its vertices counted as a share of the chain's by its triangles. Under \"streaming\" what the device "
			"holds now (MeshStreaming): the pool's bytes held for good, streamed, let go of and free, the chains by the finest "
			"level each holds, and the last plan's fit to the budget.",
			[](const Json::Value&) -> std::string {
				const auto table = MeshVaoRegistry::instance()->meshTable();
				constexpr size_t kVertexBytes = MeshVaoRegistry::kVertexBytes;
				struct Level { uint64_t meshes = 0, vertices = 0, triangles = 0, bytes = 0; };
				Level levels[kSfeMeshLodErrors + 1]{};
				Level skinned, clustered, all;
				std::vector<uint64_t> chains;
				double coarsest = 0.0;
				for (size_t id = 1; id < table.size(); ++id) {
					const auto& mesh = table[id];
					const uint64_t vertices = mesh.lodIndex == 0 ? mesh.vertexCount : 0u;
					const uint64_t bytes = vertices * kVertexBytes + uint64_t{ mesh.indexCount } * 4u;
					const auto add = [&](Level& to) {
						++to.meshes;
						to.vertices += vertices;
						to.triangles += mesh.indexCount / 3;
						to.bytes += bytes;
					};
					if (mesh.lodIndex + 1 == mesh.lodCount) {
						const auto& first = table[id - mesh.lodIndex];
						const double share = first.indexCount ? static_cast<double>(mesh.indexCount) / first.indexCount : 1.0;
						coarsest += share * first.vertexCount * kVertexBytes + mesh.indexCount * 4.0;
					}
					add(levels[(std::min)(size_t{ mesh.lodIndex }, size_t{ kSfeMeshLodErrors })]);
					add(all);
					if (mesh.skinned) {
						add(skinned);
					}
					if (mesh.clusterRoot != kSfeNoClusters) {
						add(clustered);
					}
					if (mesh.lodIndex == 0) {
						chains.push_back(0);
					}
					if (!chains.empty()) {
						chains.back() += bytes;
					}
				}
				Json::Value out;
				const auto row = [](const Level& level) {
					Json::Value one;
					one["meshes"] = static_cast<Json::UInt64>(level.meshes);
					one["vertices"] = static_cast<Json::UInt64>(level.vertices);
					one["triangles"] = static_cast<Json::UInt64>(level.triangles);
					one["MiB"] = static_cast<double>(level.bytes) / (1024.0 * 1024.0);
					return one;
				};
				out["all"] = row(all);
				for (const auto& level : levels) {
					if (level.meshes) {
						out["byLevel"].append(row(level));
					}
				}
				out["coarsestAloneMiB"] = coarsest / (1024.0 * 1024.0);
				out["skinned"] = row(skinned);
				out["clustered"] = row(clustered);
				std::sort(chains.begin(), chains.end(), std::greater<>());
				out["chains"] = static_cast<Json::UInt64>(chains.size());
				for (size_t i = 0; i < chains.size() && i < 20; ++i) {
					out["largestChainsMiB"].append(static_cast<double>(chains[i]) / (1024.0 * 1024.0));
				}
				// How many of the largest chains hold a half, 90% and 99% of the pool.
				uint64_t held = 0;
				size_t count = 0;
				for (const double share : { 0.5, 0.9, 0.99 }) {
					while (count < chains.size() && static_cast<double>(held) < share * static_cast<double>(all.bytes)) {
						held += chains[count++];
					}
					out["chainsHolding"][std::to_string(static_cast<int>(share * 100)) + "%"] = static_cast<Json::UInt64>(count);
				}
				out["streaming"] = MeshStreaming::report();
				return out.toStyledString();
			});
		bridge->addCommand("drawn",
			"What the scene's culls drew in one frame (Render::DrawCensus): {\"take\": true} takes the next frame, then {} "
			"reads it -- for each view (the camera's G-buffer, each shadow cascade by its texels a metre) by model, mesh "
			"chain and level of detail the instances drawn, one's triangles, and their vertices.",
			[](const Json::Value& args) -> std::string {
				if (args.isObject() && args.get("take", false).asBool()) {
					Render::armDrawCensus();
					return "taking the next frame";
				}
				// Its copies read on the device's thread, where buffers are mapped.
				std::string said;
				Render::DeviceThread::run([&said] { said = Render::readDrawCensus(); }, "Draw census read");
				return said;
			});
		bridge->addCommand("scene",
			"The scene that runs, and another in its place (SFE::Scenes): {\"load\": path under the content root} takes the "
			"world down and puts it together round that scene at the start of the next frame, the window and what is loaded "
			"kept; the one that runs begins anew. {} says which runs, how the last change went and every scene there is, as JSON.",
			[](const Json::Value& args) { return Scenes::command(args.isObject() ? args.get("load", "").asString() : std::string{}); });
		bridge->addCommand("reloadScene",
			"The scene file read again, and what changed in it taken up: an entity moved, turned or scaled, a model "
			"swapped, an entity new to the file made and one gone from it taken out, colliders with them. What a system "
			"built once from the scene is left as it was, and named: it waits for a restart.",
			[](const Json::Value&) {
				return PropertiesModule::PropertiesSystem::reloadScene();
			});
		bridge->addCommand("reloadTextures",
			"Every texture whose file was written since it was read, read again into the same texture. One whose size "
			"changed needs a restart.",
			[](const Json::Value&) {
				std::string unchanged;
				const size_t made = AssetsModule::TextureHandler::reloadChanged(unchanged);
				return std::to_string(made) + " textures read again" + (unchanged.empty() ? "" : "; a new size, left as they were: " + unchanged);
			});
		bridge->addCommand("bakeSurface",
			"A model's meshes unrolled round a sphere and drawn flat, on the CPU (AssetsModule::bakeSurface): {\"model\": path, "
			"\"nodes\": [names, all if none], \"centre\": [x,y,z] (else the sphere fitted to them, or to the nodes of "
			"\"fitTo\"), \"up\", \"front\", "
			"\"azimuth\": [from, to], \"polar\": [from, to] degrees, \"size\": [w, h], \"normals\": \"height\" or \"mesh\", "
			"\"colour\": png, \"normal\": png (its alpha the height)}.",
			[](const Json::Value& args) -> std::string {
				if (!args.isObject() || !args.isMember("model")) {
					return "give {\"model\": path, ...}";
				}
				auto* model = AssetsModule::ModelLoader::instance()->load(args["model"].asString());
				if (!model) {
					return "no model " + args["model"].asString();
				}
				// The meshes of the nodes a list names; all of them for none.
				const auto meshesOf = [&](const Json::Value& list) {
					std::vector<std::string> names;
					for (const auto& name : list) {
						names.push_back(name.asString());
					}
					std::vector<const MeshObject3D*> found;
					std::function<void(const Tree<MeshObject3D>&)> gather = [&](const Tree<MeshObject3D>& node) {
						if (!node.value.mesh.indices.empty()
							&& (names.empty() || std::find(names.begin(), names.end(), node.value.nodeName) != names.end())) {
							found.push_back(&node.value);
						}
						for (const auto& child : node.children) {
							gather(child);
						}
					};
					gather(model->getMeshTree());
					return found;
				};
				const auto meshes = meshesOf(args["nodes"]);
				if (meshes.empty()) {
					return "none of those meshes in " + args["model"].asString();
				}
				const auto vec3 = [&](const char* key, const Math::Vec3& otherwise) {
					return PropertiesModule::JsonUtils::getVec3(args[key], otherwise);
				};
				const auto sphere = AssetsModule::fitSphere(args.isMember("fitTo") ? meshesOf(args["fitTo"]) : meshes);
				AssetsModule::SphereUnwrap unwrap;
				unwrap.centre = vec3("centre", { sphere.x, sphere.y, sphere.z });
				unwrap.up = vec3("up", unwrap.up);
				unwrap.front = vec3("front", unwrap.front);
				for (int i = 0; i < 2; ++i) {
					unwrap.azimuth[i] = args["azimuth"].get(static_cast<Json::ArrayIndex>(i), unwrap.azimuth[i]).asFloat();
					unwrap.polar[i] = args["polar"].get(static_cast<Json::ArrayIndex>(i), unwrap.polar[i]).asFloat();
				}
				const int width = args["size"].get(0u, 1024).asInt();
				const int height = args["size"].get(1u, 512).asInt();
				const auto baked = AssetsModule::bakeSurface(meshes, unwrap, width, height, args.get("normals", "height").asString() != "mesh");
				std::string written;
				for (const auto& [key, pixels] : { std::pair{ "colour", &baked.colour }, std::pair{ "normal", &baked.normal } }) {
					if (args.isMember(key)) {
						const auto path = args[key].asString();
						// Under the application's root, as every write is, never over one of the engine's own pictures.
						written += (Render::writePng((FileSystem::root() / path).lexically_normal().string(), *pixels, baked.width, baked.height) ? " " : " NOT ") + path;
					}
				}
				char said[256];
				std::snprintf(said, sizeof(said), "%zu meshes round [%.4f, %.4f, %.4f] (fitted radius %.4f): %.1f%% drawn, radius %.4f..%.4f;",
					meshes.size(), unwrap.centre.x, unwrap.centre.y, unwrap.centre.z, sphere.w, baked.covered * 100.f, baked.radiusMin, baked.radiusMax);
				return said + written;
			});
		bridge->addCommand("setTransform",
			"An entity's transform, by the scene's {\"id\": ...} or {\"entity\": n}: \"pos\" [x,y,z], \"rotate\" [x,y,z] degrees, "
			"\"scale\" [x,y,z] or one number -- whichever are given; then where it is. One a system places every frame "
			"(the player, say) goes back there.",
			[](const Json::Value& args) -> std::string {
				auto& registry = ECSHandler::registry();
				auto entity = ecss::INVALID_ID;
				if (args.isObject() && args.isMember("entity")) {
					entity = static_cast<ecss::EntityId>(args["entity"].asUInt());
				}
				else if (args.isObject() && args.isMember("id")) {
					const auto id = args["id"].asString();
					for (const auto& [candidate, debug] : registry.view<const DebugDataComponent>()) {
						if (debug && debug->stringId == id) {
							entity = candidate;
							break;
						}
					}
				}
				if (entity == ecss::INVALID_ID) {
					return "no entity by that id; give {\"id\": ...} or {\"entity\": n}";
				}
				auto transform = registry.pinComponent<ComponentsModule::TransformComponent>(entity);
				if (!transform) {
					return "entity " + std::to_string(entity) + " has no transform";
				}
				const auto vec3 = [](const Json::Value& value) {
					return value.isArray() ? PropertiesModule::JsonUtils::getVec3(value) : Math::Vec3{ value.asFloat() };
				};
				if (args.isMember("pos")) {
					transform->setPos(vec3(args["pos"]));
				}
				if (args.isMember("rotate")) {
					transform->setRotate(vec3(args["rotate"]));
				}
				if (args.isMember("scale")) {
					transform->setScale(vec3(args["scale"]));
				}
				const auto text = [](const Math::Vec3& v) {
					char out[96];
					std::snprintf(out, sizeof(out), "[%.3f, %.3f, %.3f]", v.x, v.y, v.z);
					return std::string(out);
				};
				return "entity " + std::to_string(entity) + ": pos " + text(transform->getPos()) + ", rotate "
					+ text(transform->getRotate()) + ", scale " + text(transform->getScale());
			});
		// A number of the registry, the engine's or the application's, read or set for the session: what a script sets so
		// is never saved, and a reload, which reads the file again, takes it back. The answers are parsed by scripts: the
		// number after the last '='.
		bridge->addCommand("tweak",
			"A number of the Tweaks panel: {\"group\": ..., \"name\": ..., \"value\": a number or true/false, to set it}; then what "
			"it is. A value set so holds for this run until a reload and is never saved. {\"reload\": true} reads every number "
			"again from " + (Params::file().empty() ? std::string("the numbers file, once one is named (Params::setFile)")
				: Params::file()) + ".",
			[](const Json::Value& args) -> std::string {
				if (!args.isObject()) {
					return "give {group, name[, value]} or {reload}";
				}
				if (args.get("reload", false).asBool()) {
					const auto named = Params::file();
					if (named.empty()) {
						return "no numbers file named";
					}
					return Params::load() ? "tweaks read again from " + named : "no " + named + " to read";
				}
				const auto group = args.get("group", "").asString();
				const auto name = args.get("name", "").asString();
				Params::Seen seen{};
				if (!Params::see(group, name, seen)) {
					return "no tweak " + group + " / " + name;
				}
				if (args.isMember("value")) {
					const auto& value = args["value"];
					if ((!value.isNumeric() && !value.isBool())
						|| !Params::setSession(group, name, value.asDouble(), Params::Session::UntilReload)) {
						return "not a value for " + group + " / " + name;
					}
					Params::see(group, name, seen);
				}
				// As the number is: a float to six decimals, an int whole, a bool 1 or 0.
				const auto said = group + " / " + name + " = ";
				switch (seen.type) {
				case Params::Type::Int: return said + std::to_string(static_cast<int>(seen.value));
				case Params::Type::Bool: return said + std::to_string(seen.value != 0.0 ? 1 : 0);
				default: return said + std::to_string(static_cast<float>(seen.value));
				}
			});
		// What the lighting draws, as --debug-term sets it at the start, changed while it runs; held for the session like a
		// tweak, so a reload takes it back to what the command line said.
		bridge->addCommand("debugTerm",
			"What the lighting draws, as --debug-term: {\"term\": n} (0 the picture, 1 shadow, 4 albedo, 5 normals, 6 AO, 15 "
			"material AO); then which.",
			[](const Json::Value& args) -> std::string {
				if (args.isObject() && args.isMember("term")) {
					Params::setSession(Render::kDebugViewGroup, Render::kDebugViewName, args["term"].asInt(), Params::Session::UntilReload);
				}
				return "debug term " + std::to_string(Render::debugView());
			});
		// Keys and the mouse's buttons held and let go, and its wheel turned, by a command: the input a script sends is the
		// window's, given to every listener of it (InputHandler) as the window gives it. Only the panels, which hear the
		// window itself, do not hear it.
		bridge->addCommand("press",
			"A key or a mouse button held or let go as from the keyboard or the mouse: {\"key\": " + CoreModule::keyNames()
			+ ", or LMB, RMB, MMB (at the cursor where it is), \"down\": true or false (true if left out)}; or {\"wheel\": "
			"notches} the mouse wheel turned.",
			[](const Json::Value& args) -> std::string {
				const auto give = "give {\"key\": " + CoreModule::keyNames() + ", or LMB, RMB, MMB, \"down\": true or false}, "
					"or {\"wheel\": notches}";
				if (args.isObject() && args.isMember("wheel")) {
					if (!args["wheel"].isNumeric()) {
						return give;
					}
					CoreModule::InputHandler::injectScroll(0.0, args["wheel"].asDouble());
					return "wheel turned " + args["wheel"].asString();
				}
				const auto name = args.isObject() ? args.get("key", "").asString() : std::string();
				const auto button = CoreModule::buttonNamed(name);
				const auto key = CoreModule::keyNamed(name);
				if (!button && key == CoreModule::InputKey::UNKNOWN) {
					return give;
				}
				const bool down = args.get("down", true).asBool();
				const int action = static_cast<int>(down ? CoreModule::InputEventType::PRESS : CoreModule::InputEventType::RELEASE);
				if (button) {
					// At the cursor where it is, as the window gives a click.
					CoreModule::InputHandler::mouseBtnInput(static_cast<int>(*button), action, 0);
				}
				else {
					CoreModule::InputHandler::injectKey(static_cast<int>(key), action);
				}
				return name + (down ? " held" : " let go");
			});
		// What gives each action (Input.h), as a script finds the key to press for one.
		bridge->addCommand("controls", "Every action and the keys and buttons that give it: {\"action\": controls, ...}.",
			[](const Json::Value&) -> std::string {
				Json::Value all(Json::objectValue);
				for (const auto action : Input::actions()) {
					all[Input::nameOf(action)] = Input::controlsText(action);
				}
				Json::StreamWriterBuilder writer;
				writer["indentation"] = "";
				return Json::writeString(writer, all);
			});
	}

	void Engine::update() {
		// A frame begins for the long-frame sampler (LONG_FRAME_SAMPLES), so all of it is sampled.
		Debug::LongFrameSampler::frame();
		if (!checkNeedClose()) {
			return;
		}
		// The frame before closed for the profiler, before anything of this one is timed.
		Debug::Profiler::frame();
		// What the frames before left to load or make, asked before any system of this one runs.
		Pending::frame();
		// The device moved to another backend where that was asked, before anything of this frame goes to it.
		{
			std::optional<GraphicsBackend> asked;
			{
				std::lock_guard lock(gBackendMutex);
				asked.swap(gBackendAsked);
			}
			if (asked) {
				changeBackend(*asked);
			}
		}
		// And another scene's world in this one's place, where that was.
		Scenes::frame();

		// The display the player set (Window::setDisplay), put on the screen between frames. A picture of another size has
		// every pass make its targets again, and the camera takes its new shape.
		if (mWindow && mWindow->applyDisplay()) {
			// The window's new sizes, for the device's thread.
			takeSurface();
			if (auto* renderSystem = ECSHandler::getSystem<SystemsModule::RenderSystem>()) {
				renderSystem->resize();
			}
			if (auto* cameras = ECSHandler::getSystem<SystemsModule::CameraSystem>()) {
				if (auto camera = ECSHandler::registry().pinComponent<CameraComponent>(cameras->getCurrentCamera())) {
					const auto& screen = mWindow->getScreenData();
					camera->getProjection().setAspect(static_cast<float>(screen.width) / static_cast<float>(screen.height));
				}
			}
		}

		// The frame begun on the device's thread once the one before is recorded there, waiting for its slot on the GPU:
		// what the systems send to the device meanwhile goes up with it. Not waited for: this thread goes on with the
		// systems while the device's records the frame before, and waits for that in RenderSystem::update, so it never
		// gets more than a frame ahead of the device's thread, nor that ahead of the GPU's frames in flight.
		if (mRHI) {
			Render::DeviceThread::post([this] { mRHI->beginFrame(); }, "Begin frame");
		}
		// Then everything that arrived since the last frame, all of it before any system reads it: nothing polled in a
		// frame is left for the next. The window's input first, then the commands, a script's press among them.
		if (auto* window = getMainWindow()) {
			SFE_PROFILE_ZONE("Input");
			// Minimized, nothing goes to the screen (the renderer ends its frames unpresented) and nothing waits for it: the
			// frames would race on as fast as they go. Each waits for the window's events instead, as long as a frame is to
			// take then; the world, the network and the commands go on all the while.
			static float& kMinimizedFrame = Params::value("Window", "minimized frame", 1.f / 60.f,
				{ .help = "How long a frame takes while the window is minimized, seconds: it waits that long for the window's "
						  "events, nothing being drawn on the screen meanwhile (0: frames as fast as they go).",
				  .min = 0.f, .max = 0.25f });
			if (kMinimizedFrame > 0.f && glfwGetWindowAttrib(window, GLFW_ICONIFIED)) {
				glfwWaitEventsTimeout(kMinimizedFrame);
			}
			else {
				glfwPollEvents();
			}
		}
		// The window as its events left it, for the device's thread.
		takeSurface();
		// The commands asked for since the last frame, now that it has begun and nothing of it is recorded yet: what they
		// upload goes with the frame's own uploads.
		if (RuntimeBridge::RuntimeBridge::isAlive()) {
			SFE_PROFILE_ZONE("Bridge commands");
			RuntimeBridge::RuntimeBridge::instance()->runQueued();
		}
		// New code for the running program, put in here, before any system of the frame runs (HotPatch.h).
		{
			SFE_PROFILE_ZONE("Hot patch");
			HotPatch::frame();
		}
		// The frame before, finished on the GPU, taken into a video being made, as long as it was drawn over.
		Render::VideoRecorder::instance().frame(mDeltaTime);
		updateDelta();

		mCore.update(mDeltaTime);

		//getWindow()->swapBuffers();

		// The run's own limit, or a lower one as the number has it now.
		static int& mostFrames = Params::value("Frame", "most a second", 0, { .help = "Frames a second at most, where that is fewer "
			"than the run is held to (--max-fps): 0 as the run has it.", .min = 0.f, .max = 1000.f });
		if (const int fps = pacedFps(*mConfig, mostFrames); fps != gPacedFps) {
			gPacer.start(gPacedFps = fps);
		}
		if (gPacer.paced()) {
			SFE_PROFILE_ZONE(Debug::Profiler::kIdle);
			gPacer.endFrame();
		}
	}

	namespace {
		// The clocks as the frame being recorded reads them (publishFrame).
		struct FrameClocks {
			float delta = 0.f;
			double animation = 0.0;
			bool taken = false;
		} gFrameClocks;

		bool clocksFromFrame() {
			return WorldGuard::tClosed && gFrameClocks.taken;
		}
	}

	float Engine::getDeltaTime() const {
		return clocksFromFrame() ? gFrameClocks.delta : mDeltaTime.load(std::memory_order_relaxed);
	}

	double Engine::animationClock() const {
		return clocksFromFrame() ? gFrameClocks.animation : mAnimationClock.load(std::memory_order_relaxed);
	}

	void Engine::publishFrame() {
		takeSurface();
		gFrameClocks = { mDeltaTime, mAnimationClock, true };
		Clocks::publishFrame();
	}

	int Engine::getFPS() const {
		return mFPS;
	}

	void Engine::updateDelta() {
		// A capture steps at a fixed rate: wall-clock deltas make everything time-dependent
		// (TAA history, volumetrics) land differently on a faster or slower run, which would
		// show up as a backend difference when it is only a timing difference.
		const float fixedDeltaTime = mConfig->fixedDeltaTime;
		const bool capturing = mConfig->capture.enabled;
		const bool stepped = !realTime(*mConfig);
		float delta = 0.f;
		if (stepped) {
			// Assigned, not derived from an accumulated clock: a float clock loses bits as it grows, and the
			// difference of two of its values would stop being exactly the step.
			delta = fixedDeltaTime > 0.f ? fixedDeltaTime : 1.f / 60.f;
			mLastFrame += delta;
		}
		else {
			const double currentFrame = clockSeconds();
			const auto raw = static_cast<float>(currentFrame - mLastFrame);
			mLastFrame = currentFrame;
			// The GPU turns frames out at a steady pace, but they reach the CPU in bursts -- two quick frames and a long
			// one -- so the real duration jitters though nothing on screen does, and everything moved by it judders. The
			// step is the mean of the last few instead; over any stretch the steps still add up to the time that passed.
			// A real stall is not spread out: it is stepped as it came, and does not count towards the mean.
			float mean = 0.f;
			for (size_t i = 0; i < mRecentCount; ++i) {
				mean += mRecentDeltas[i];
			}
			mean = mRecentCount ? mean / static_cast<float>(mRecentCount) : raw;
			if (mRecentCount == mRecentDeltas.size() && raw > mean * 3.f) {
				delta = raw;
			}
			else {
				mRecentDeltas[mRecentNext] = raw;
				mRecentNext = (mRecentNext + 1) % mRecentDeltas.size();
				mRecentCount = (std::min)(mRecentCount + 1, mRecentDeltas.size());
				for (size_t i = 0; i < mRecentCount; ++i) {
					delta += mRecentDeltas[i];
				}
				delta /= static_cast<float>(mRecentCount);
			}
		}

		mDeltaTime = delta;

		// A capture holds the pose still, unless it runs at a fixed step: then a clip plays the same way on every run. A
		// hold (Clocks::hold) stands it still at its own time whatever the step.
		mAnimationClock = Clocks::beginFrame(stepped ? mLastFrame : -1.0, !capturing || fixedDeltaTime > 0.f ? delta : 0.f);

		mFramesCounter++;
		mFramesTimer += delta;
		if (mFramesTimer >= 1.f) {
			mFPS = mFramesCounter;
			mFramesCounter = 0;
			mFramesTimer = 0.f;
		}
	}

	bool Engine::isAlive() const {
		return mAlive;
	}

	bool Engine::checkNeedClose() {
		if (!mWindow) {
			mAlive = false;
			return false;
		}
		if (!mPresentToScreen) {
			mAlive = true;
			return true;
		}
		mAlive = !mWindow->isClosing();
		return mAlive;
	}


	GLFWwindow* Engine::getMainWindow() const {
		return mWindow ? mWindow->getWindow() : nullptr;
	}

	Render::Window* Engine::getWindow() const {
		return mWindow;
	}

	bool Engine::isMainThread() {
		return mMainThreadID == std::this_thread::get_id();
	}

	// A default run until init(config) says what this one is; the RHI's object is made there.
	Engine::Engine() : mConfig(std::make_unique<EngineConfig>()) {}

	Engine::~Engine() {
		Debug::LongFrameSampler::stop();
		HotPatch::shutdown();
		// The device back on this thread for the rest, as in the load: what was queued for it done first, the GPU idle.
		finishDevice();
		mCore.shutdown();
		Tasks::shutdown();
		if (mRHI) {
			if (mWindow && mWindow->getWindow() && activeGraphicsBackend() == GraphicsBackend::OpenGL) {
				glfwMakeContextCurrent(mWindow->getWindow());
			}
			mRHI->cleanup();
			delete mRHI;
			mRHI = nullptr;
		}
		destroyWindow();
	}

	void Engine::askBackend(const GraphicsBackend backend) {
		std::lock_guard lock(gBackendMutex);
		gBackendAsked = backend;
	}

	std::string Engine::lastBackendChange() const {
		std::lock_guard lock(gBackendMutex);
		return gBackendChange;
	}

	void Engine::changeBackend(const GraphicsBackend next) {
		auto* front = static_cast<Render::RhiSwitch*>(mRHI);
		const GraphicsBackend was = activeGraphicsBackend();
		const auto said = [&](std::string text, const bool error) {
			if (error) {
				LogsModule::Logger::LOG_ERROR("backend: %s", text.c_str());
			}
			else {
				LogsModule::Logger::LOG_INFO("backend: %s", text.c_str());
			}
			std::lock_guard lock(gBackendMutex);
			gBackendChange = std::move(text);
		};
		// The same backend is the device made anew; None, which draws nothing, has no window to change and is changed only
		// to itself.
		if (!front || (next != GraphicsBackend::None && (!mWindow || !mWindow->getWindow()))) {
			said("no window and device to change", true);
			return;
		}
		if ((next == GraphicsBackend::None) != (was == GraphicsBackend::None)) {
			said(std::string("not changed from ") + graphicsBackendName(was) + " to " + graphicsBackendName(next), true);
			return;
		}
#ifdef _WIN32
		if (mWindow->isEmbeddedInHost()) {
			said("not moved: the window is embedded in a host", true);
			return;
		}
#endif
		// The device back on this thread while it changes; OpenGL's context with it.
		const bool running = Render::DeviceThread::running();
		takeDevice();

		using Clock = std::chrono::steady_clock;
		const auto began = Clock::now();
		// Every part lets go of all it has on the device, the world going on as it was (Render::DeviceLife): the device
		// changes empty.
		mRHI->waitIdle();
		Render::DeviceLife::endAll();
		mRHI->waitIdle();
		const auto ended = Clock::now();

		std::string why;
		const auto result = front->change(next, [this](const GraphicsBackend kind) {
			Render::setActiveGraphicsBackend(kind);
			if (kind == GraphicsBackend::None) {
				return true;
			}
			// A window for the backend that makes the device next: OpenGL's has a context, every other backend's none. One
			// that cannot be made leaves the window as it was, and no device is made on that backend (RhiSwitch::change).
			const bool context = kind == GraphicsBackend::OpenGL;
			if (!mWindow->remake(context)) {
				LogsModule::Logger::LOG_ERROR("backend: no window for %s could be made", graphicsBackendName(kind));
				return false;
			}
			glfwSetWindowTitle(mWindow->getWindow(), titleOn(mWindow->title(), kind).c_str());
			if (context) {
				glfwMakeContextCurrent(mWindow->getWindow());
				glfwSwapInterval(0);
			}
			takeSurface();
			return true;
		}, &why);
		const auto changed = Clock::now();

		// Every part made again on the device there is now -- the next one's, or the old one's where it was not changed --
		// from the world as it is.
		Render::DeviceLife::beginAll();
		const auto begun = Clock::now();

		// The device's thread again, as start() made it.
		if (running) {
			giveDevice();
		}
		takeSurface();
		const auto seconds = [](const Clock::time_point from, const Clock::time_point to) { return std::chrono::duration<double>(to - from).count(); };
		char text[256];
		std::snprintf(text, sizeof(text), "%s -> %s: %.2f s (let go %.2f, device %.2f, made again %.2f)", graphicsBackendName(was),
			graphicsBackendName(activeGraphicsBackend()), seconds(began, begun), seconds(began, ended), seconds(ended, changed), seconds(changed, begun));
		const bool moved = result == Render::RhiSwitch::Change::Made;
		said(moved ? std::string(text) : why + "; " + text, !moved);
		// No device on either backend: on None, nothing drawn, so the application closes rather than run blind.
		if (result == Render::RhiSwitch::Change::NoDevice) {
			LogsModule::Logger::LOG_ERROR("backend: %s; the application closes", why.c_str());
			if (mWindow) {
				mWindow->setShouldClose(true);
			}
		}
	}

	void Engine::takeSurface() {
		const auto surface = mRhiHost.liveSurface();
		std::lock_guard lock(gSurfaceMutex);
		gSurface = surface;
		gSurfaceTaken = true;
	}

	Render::RhiSurface Engine::RhiHostAdapter::surface() const {
		if (!isMainThread()) {
			std::lock_guard lock(gSurfaceMutex);
			if (gSurfaceTaken) {
				return gSurface;
			}
		}
		return liveSurface();
	}

	Render::RhiSurface Engine::RhiHostAdapter::liveSurface() const {
		Render::RhiSurface surface;
		auto* window = mEngine->getWindow();
		if (!window) {
			return surface;
		}
		const auto& screen = window->getScreenData();
		surface.window = window->getWindow();
		surface.visible = window->isVisible();
		surface.width = screen.width;
		surface.height = screen.height;
		// The picture shown: the resolved one, the window's size where the temporal resolve draws the render up to it.
		surface.renderWidth = screen.postW;
		surface.renderHeight = screen.postH;
		surface.backbufferWidth = screen.backbufferW;
		surface.backbufferHeight = screen.backbufferH;
		return surface;
	}

	std::string Engine::RhiHostAdapter::loadShaderSource(std::string_view path) const {
		return ShaderModule::ShaderBase::loadShaderCode(path);
	}

	// Compiled SPIR-V is a cache like any other the application's runs make, kept with them (cacheRoot) and never in
	// the engine's shaders: the engine's assets stay as shipped, and two applications on one engine do not overwrite each
	// other's binaries of a shader both have by name.
	std::filesystem::path Engine::RhiHostAdapter::shaderCacheDir() const {
		return (FileSystem::cacheRoot() / "spirv").lexically_normal();
	}

	// Log only. Retitling the window from here ran inside a frame, where the resulting window message
	// reached ImGui's GLFW hook mid-frame and crashed.
	void Engine::RhiHostAdapter::onShaderCompile(std::string_view name, bool finished) const {
		if (!finished) {
			LogsModule::Logger::LOG_INFO("compiling shader %s", std::string(name).c_str());
		}
	}

	void Engine::RhiHostAdapter::sideBySide(const size_t count, const std::function<void(size_t)>& f) const {
		LoadTrace::Step step("shaders and pipelines");
		Tasks::forEach(count, f, 1, "Shaders and pipelines");
	}
}
