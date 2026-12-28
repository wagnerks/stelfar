#include "Window.h"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <functional>

#include <json/value.h>

#include "core/FileSystem.h"
#include "core/Params.h"
#include "logsModule/logger.h"
#include "renderModule/DeviceThread.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#define GLFW_EXPOSE_NATIVE_WIN32
#include <GLFW/glfw3native.h>
#endif

namespace SFE::Render {
	void errorCallback(int error, const char* description) {
		LogsModule::Logger::LOG_ERROR("GLFW Error: %d, %s\n", error, description);
	}

	WindowSystem::~WindowSystem() {
		for (auto& [title, window] : mWindows) {
			delete window;
		}

		mWindows.clear();
	}

	void WindowSystem::init() {
		if (mInited) {
			return;
		}
		mInited = true;

		if (!glfwInit()) {
			return;
		}

		glfwSetErrorCallback(errorCallback);
	}

	Window* WindowSystem::createWindow(const std::string& windowName, GLFWwindow* share, int w, int h, const WindowHints& hints) {
		const auto it = mWindows.find(windowName);
		if (it != mWindows.end()) {
			return it->second;
		}

		const auto window = new Window(w, h, windowName, share, hints);
		mWindows[windowName] = window;

		return window;
	}

	void WindowSystem::deleteWindow(const std::string& windowName) {
		const auto it = mWindows.find(windowName);
		if (it != mWindows.end()) {
			delete it->second;
			mWindows.erase(it);
		}
	}

	void WindowHints::apply() {
		for (auto& [hint, value] : bools) {
			glfwWindowHint(hint, value);
		}

		for (auto& [hint, value] : ints) {
			glfwWindowHint(hint, value);
		}

		for (auto& [hint, value] : strings) {
			glfwWindowHintString(hint, value.c_str());
		}
	}

	Window::~Window() {
		if (mWindow) {
			glfwDestroyWindow(mWindow);
			windows.erase(mWindow);
		}
	}

	Window::Window(int w, int h, const std::string& title, GLFWwindow* share, const WindowHints& hints) {
		create(w, h, title, share, hints);
	}

	Window::Window(int w, int h, const std::string& title) : mTitle(title), mHeadless(true) {
		data.width = w;
		data.height = h;
		data.renderW = w;
		data.renderH = h;
		data.postW = w;
		data.postH = h;
		data.backbufferW = w;
		data.backbufferH = h;
	}

	void Window::create(int w, int h, const std::string& title, GLFWwindow* share, WindowHints hints) {
		data.width = w;
		data.height = h;
		mHints = hints;

		hints.apply();
		//glfwWindowHint(GLFW_OPENGL_DEBUG_CONTEXT, GLFW_TRUE);
		mNoApi = hints.ints.contains(CLIENT_API) && hints.ints.at(CLIENT_API) == GLFW_NO_API;
		mTitle = title;
		mWindow = glfwCreateWindow(w, h, title.c_str(), nullptr, share);
		if (!mWindow) {
			LogsModule::Logger::LOG_FATAL(false, "Failed to create glfw window \"%s\"", title.c_str());
			return;
		}
		windows[mWindow] = this;
		
		if (!mNoApi) {
			glfwMakeContextCurrent(mWindow);
		}

		glfwGetWindowPos(mWindow, &data.posX, &data.posY);

		glfwGetWindowSize(mWindow, &data.width, &data.height);
		glfwGetWindowContentScale(mWindow, &data.renderScaleW, &data.renderScaleH);
		glfwGetFramebufferSize(mWindow, &data.backbufferW, &data.backbufferH);
		// Internal render resolution stays at requested size (matches editor shared-context window).
		data.renderW = w;
		data.renderH = h;
		data.postW = w;
		data.postH = h;
		data.width = w;
		data.height = h;
		glfwDefaultWindowHints();

		glfwSetWindowPosCallback(mWindow, [](GLFWwindow* window, int x, int y) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					win->data.posX = x;
					win->data.posY = y;
					if (win->onPosChange) {
						win->onPosChange(x, y);
					}
				}
			}
		});

		glfwSetFramebufferSizeCallback(mWindow, [](GLFWwindow* window, int width, int height) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					win->data.backbufferW = width;
					win->data.backbufferH = height;
					if (win->onFramebufferResize) {
						win->onFramebufferResize(width, height);
					}
				}
			}
		});

		glfwSetKeyCallback(mWindow, [](GLFWwindow* window, int key, int scancode, int action, int mods) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					// Alt+Enter: the whole screen or a window again, the player's display turned (displayToggled). The
					// same on every backend: Direct3D's own is turned off (DXGI_MWA_NO_ALT_ENTER). Not told to the
					// application, press nor release: its Enter would choose in a menu.
					const bool enter = key == GLFW_KEY_ENTER || key == GLFW_KEY_KP_ENTER;
					if (enter && action == GLFW_PRESS && (mods & GLFW_MOD_ALT) != 0 && win->mDisplayOwned) {
						win->mEnterTaken = key;
						win->setDisplay(displayToggled(win->mDisplay, win->mWindowedDisplay, win->mFullDisplay));
						return;
					}
					if (enter && key == win->mEnterTaken) {
						win->mEnterTaken = action == GLFW_RELEASE ? 0 : key;
						return;
					}
					if (windows[window]->keyCallback) {
						windows[window]->keyCallback(key, scancode, action, mods);
					}
				}
			}
		});

		glfwSetMouseButtonCallback(mWindow, [](GLFWwindow* window, int btn, int act, int mode) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					if (windows[window]->mouseButtonCallback) {
						windows[window]->mouseButtonCallback(btn, act, mode);
					}
				}
			}
		});

		glfwSetCursorPosCallback(mWindow, [](GLFWwindow* window, double xPos, double yPos) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					if (windows[window]->cursorPosCallback) {
						windows[window]->cursorPosCallback(xPos, yPos);
					}
				}
			}
		});

		glfwSetScrollCallback(mWindow, [](GLFWwindow* window, double xOffset, double yOffset) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					if (windows[window]->scrollCallback) {
						windows[window]->scrollCallback(xOffset, yOffset);
					}
				}
			}
		});

		glfwSetCharCallback(mWindow, [](GLFWwindow* window, unsigned int character) {
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					if (win->characterCallback) {
						win->characterCallback(character);
					}
				}
			}
		});

		glfwSetWindowCloseCallback(mWindow, [](GLFWwindow* window) {
			if (!glfwGetWindowAttrib(window, GLFW_VISIBLE)) {
				glfwSetWindowShouldClose(window, GLFW_FALSE);
				return;
			}
			if (windows.contains(window)) {
				if (const auto win = windows[window]) {
					if (win->onCloseCallback) {
						win->onCloseCallback();
					}
				}
			}
		});
	}

	bool Window::isClosing() const {
		if (mHeadless) {
			return mHeadlessClosing;
		}
		if (!mWindow) {
			return true;
		}
		return glfwWindowShouldClose(mWindow);
	}

	bool Window::isVisible() const {
		return mWindow && glfwGetWindowAttrib(mWindow, GLFW_VISIBLE);
	}

	void Window::show() const {
		if (mWindow) {
			glfwShowWindow(mWindow);
		}
	}

	void Window::hide() const {
		if (mWindow) {
			glfwHideWindow(mWindow);
		}
	}

	void Window::swapBuffers() const {
		if (!mWindow) {
			return;
		}
		glfwSwapBuffers(mWindow);
	}

	bool Window::remake(const bool context) {
		// No window to make: the device is made without one, as it was at the start.
		if (mHeadless) {
			return true;
		}
		if (!mWindow) {
			return false;
		}
#ifdef _WIN32
		// A host's window is the host's: kept, and it serves where it already has what is asked of it.
		if (mEmbeddedInHost) {
			return mNoApi == !context;
		}
#endif
		const CoreModule::ViewportData kept = data;
		const bool visible = isVisible();
		const int cursor = glfwGetInputMode(mWindow, GLFW_CURSOR);
		const int raw = glfwGetInputMode(mWindow, GLFW_RAW_MOUSE_MOTION);
		if (glfwGetCurrentContext() == mWindow) {
			glfwMakeContextCurrent(nullptr);
		}
		// The old one kept until the new one is made: where it cannot be, the old one is the window still, as it was.
		GLFWwindow* const old = mWindow;
		const WindowHints oldHints = mHints;
		const bool oldNoApi = mNoApi;
		const std::string oldTitle = mTitle;
		mWindow = nullptr;

		WindowHints made = mHints;
		if (context) {
			made.ints.erase(CLIENT_API);
		}
		else {
			made.ints[CLIENT_API] = GLFW_NO_API;
		}
		WindowHints hints = made;
		// Shown once it is in place, as it was.
		hints.bools[VISIBLE] = false;
		create(kept.width, kept.height, oldTitle, nullptr, hints);
		if (!mWindow) {
			mWindow = old;
			mHints = oldHints;
			mNoApi = oldNoApi;
			mTitle = oldTitle;
			data = kept;
			// It serves still where it has what is asked of it.
			return mNoApi == !context;
		}
		mHints = std::move(made);
		windows.erase(old);
		glfwDestroyWindow(old);
		// The sizes the picture is drawn at as they were, not the window's (create sets them so).
		data.renderW = kept.renderW;
		data.renderH = kept.renderH;
		data.postW = kept.postW;
		data.postH = kept.postH;
		glfwSetWindowPos(mWindow, kept.posX, kept.posY);
		glfwSetInputMode(mWindow, GLFW_CURSOR, cursor);
		if (glfwRawMouseMotionSupported()) {
			glfwSetInputMode(mWindow, GLFW_RAW_MOUSE_MOTION, raw);
		}
		// The player's display put on it again at the next frame (applyDisplay): a whole screen or a frameless window.
		if (mDisplayOwned) {
			mDisplayDirty = true;
		}
		if (visible) {
			show();
		}
		return true;
	}

	void Window::setInputMode(CursorType type) {
		if (mWindow) {
			glfwSetInputMode(mWindow, GLFW_CURSOR, type);
		}
	}

	void Window::close() {
		setShouldClose(true);
	}

	void Window::setShouldClose(const bool close) {
		if (mHeadless) {
			mHeadlessClosing = close;
		}
		else if (mWindow) {
			glfwSetWindowShouldClose(mWindow, close);
		}
	}

	namespace {
		// Above one the picture is drawn bigger than the window and shrunk onto it: supersampling, and a way to measure
		// a frame at a size no monitor here has (a 1920 x 1080 window at 2 is drawn at 3840 x 2160).
		constexpr float kMostRenderScale = 2.f;

		std::string displayFile() {
			return (std::filesystem::current_path() / "display.json").string();
		}
	}

	DisplaySettings displayFromJson(const Json::Value& json, DisplaySettings settings) {
		if (!json.isObject()) {
			return settings;
		}
		const auto mode = json["mode"].isString() ? json["mode"].asString() : std::string();
		for (size_t i = 0; i < std::size(kDisplayModeNames); ++i) {
			if (mode == kDisplayModeNames[i]) {
				settings.mode = static_cast<DisplayMode>(i);
			}
		}
		if (json["width"].isInt() && json["height"].isInt()) {
			settings.width = json["width"].asInt();
			settings.height = json["height"].asInt();
		}
		if (json["scale"].isNumeric()) {
			settings.scale = std::clamp(json["scale"].asFloat(), kLeastRenderScale, kMostRenderScale);
		}
		if (json["frameInfo"].isBool()) {
			settings.frameInfo = json["frameInfo"].asBool();
		}
		return settings;
	}

	DisplaySettings displayToggled(const DisplaySettings& now, const std::optional<DisplaySettings>& windowed,
		const std::optional<DisplaySettings>& full) {
		const bool toFull = now.mode == DisplayMode::Windowed;
		const DisplaySettings first{ .mode = toFull ? DisplayMode::Borderless : DisplayMode::Windowed, .width = now.width, .height = now.height };
		auto next = (toFull ? full : windowed).value_or(first);
		next.scale = now.scale;
		next.frameInfo = now.frameInfo;
		return next;
	}

	DisplaySettings loadDisplaySettings() {
		Json::Value json;
		std::error_code error;
		if (std::filesystem::exists(displayFile(), error)) {
			FileSystem::readJson(displayFile(), json);
		}
		return displayFromJson(json, {});
	}

	void saveDisplaySettings(const DisplaySettings& settings) {
		Json::Value json;
		json["mode"] = kDisplayModeNames[static_cast<size_t>(settings.mode)];
		json["width"] = settings.width;
		json["height"] = settings.height;
		json["scale"] = settings.scale;
		json["frameInfo"] = settings.frameInfo;
		FileSystem::writeJson(displayFile(), json);
	}

	GLFWmonitor* Window::displayMonitor() const {
		if (auto* monitor = glfwGetWindowMonitor(mWindow)) {
			return monitor;
		}
		int x = 0, y = 0, w = 0, h = 0;
		glfwGetWindowPos(mWindow, &x, &y);
		glfwGetWindowSize(mWindow, &w, &h);
		int count = 0;
		auto** monitors = glfwGetMonitors(&count);
		for (int i = 0; i < count; ++i) {
			int monitorX = 0, monitorY = 0;
			glfwGetMonitorPos(monitors[i], &monitorX, &monitorY);
			const auto* mode = glfwGetVideoMode(monitors[i]);
			if (mode && x + w / 2 >= monitorX && x + w / 2 < monitorX + mode->width && y + h / 2 >= monitorY
				&& y + h / 2 < monitorY + mode->height) {
				return monitors[i];
			}
		}
		return glfwGetPrimaryMonitor();
	}

	std::vector<std::pair<int, int>> Window::displaySizes(const DisplayMode mode) const {
		std::vector<std::pair<int, int>> sizes;
		auto* monitor = mWindow ? displayMonitor() : nullptr;
		const auto* own = monitor ? glfwGetVideoMode(monitor) : nullptr;
		if (!own) {
			return sizes;
		}
		if (mode == DisplayMode::Borderless) {
			return { { own->width, own->height } };
		}
		int count = 0;
		const auto* modes = glfwGetVideoModes(monitor, &count);
		for (int i = 0; i < count; ++i) {
			sizes.emplace_back(modes[i].width, modes[i].height);
		}
		if (mode == DisplayMode::Windowed) {
			sizes.insert(sizes.end(), { { 2560, 1440 }, { 1920, 1080 }, { 1600, 900 }, { 1280, 720 } });
			// Lower than the monitor, so its title bar is on the screen too.
			std::erase_if(sizes, [own](const auto& size) { return size.first > own->width || size.second >= own->height; });
		}
		std::ranges::sort(sizes, std::greater{});
		sizes.erase(std::unique(sizes.begin(), sizes.end()), sizes.end());
		return sizes;
	}

	void Window::setDisplay(DisplaySettings settings) {
		const auto sizes = displaySizes(settings.mode);
		if (!sizes.empty() && std::ranges::find(sizes, std::pair{ settings.width, settings.height }) == sizes.end()) {
			settings.width = sizes.front().first;
			settings.height = sizes.front().second;
		}
		mDisplayDirty |= !mDisplayOwned || settings.mode != mDisplay.mode || settings.width != mDisplay.width
			|| settings.height != mDisplay.height || settings.scale != mDisplay.scale;
		mDisplay = settings;
		mDisplayOwned = true;
		(settings.mode == DisplayMode::Windowed ? mWindowedDisplay : mFullDisplay) = settings;
	}

	bool Window::applyDisplay() {
		static float& mostScale = SFE::Params::value("Render", "most scale", 2.f, { .help = "The picture drawn at no more than this "
			"share of the window along each side, whatever the display's own scale: lower to spare the GPU.",
			.min = kLeastRenderScale, .max = 2.f });
		static float cutTo = 2.f; // as it was last put on the screen
		const float most = std::clamp(mostScale, kLeastRenderScale, 2.f);
		if (!mWindow || (!mDisplayDirty && most == cutTo)) {
			return false;
		}
		// The device's thread may still record the frame before with the window's sizes as they were.
		Render::DeviceThread::run([] {}, "Display");
		cutTo = most;
		const auto drawnAt = [&](const int w, const int h, const float scale) {
			const int renderW = (std::max)(1, static_cast<int>(std::lround(static_cast<float>(w) * (std::min)(scale, most))));
			const int renderH = (std::max)(1, static_cast<int>(std::lround(static_cast<float>(h) * (std::min)(scale, most))));
			if (w == data.width && h == data.height && renderW == data.renderW && renderH == data.renderH) {
				return false;
			}
			data.setSize(w, h);
			data.renderW = renderW;
			data.renderH = renderH;
			return true;
		};
		if (!mDisplayDirty) {
			return drawnAt(data.width, data.height, mDisplayOwned ? mDisplay.scale : 1.f);
		}
		mDisplayDirty = false;
		auto* monitor = displayMonitor();
		const auto* own = glfwGetVideoMode(monitor);
		if (!own) {
			return false;
		}
		const int w = mDisplay.width;
		const int h = mDisplay.height;
		// The size is the player's to set here, not the frame's to drag.
		glfwSetWindowAttrib(mWindow, GLFW_RESIZABLE, GLFW_FALSE);
		if (mDisplay.mode == DisplayMode::Fullscreen) {
			glfwSetWindowMonitor(mWindow, monitor, 0, 0, w, h, own->refreshRate);
		}
		else if (mDisplay.mode == DisplayMode::Borderless) {
			int x = 0, y = 0;
			glfwGetMonitorPos(monitor, &x, &y);
			glfwSetWindowAttrib(mWindow, GLFW_DECORATED, GLFW_FALSE);
			glfwSetWindowMonitor(mWindow, nullptr, x, y, w, h, GLFW_DONT_CARE);
		}
		else {
			// In the middle of the monitor's free area, its title bar on it.
			int x = 0, y = 0, areaW = 0, areaH = 0, top = 0;
			glfwGetMonitorWorkarea(monitor, &x, &y, &areaW, &areaH);
			glfwSetWindowAttrib(mWindow, GLFW_DECORATED, GLFW_TRUE);
			glfwSetWindowMonitor(mWindow, nullptr, x, y, w, h, GLFW_DONT_CARE);
			glfwGetWindowFrameSize(mWindow, nullptr, &top, nullptr, nullptr);
			glfwSetWindowPos(mWindow, x + (std::max)(0, (areaW - w) / 2), y + top + (std::max)(0, (areaH - top - h) / 2));
		}
		return drawnAt(w, h, mDisplay.scale);
	}

#ifdef _WIN32
	void* Window::getNativeHandle() const
	{
		return mWindow ? reinterpret_cast<void*>(glfwGetWin32Window(mWindow)) : nullptr;
	}

	bool Window::embedInHost(void* ownerHwnd, int screenX, int screenY, int w, int h)
	{
		if (!mWindow || w <= 0 || h <= 0) {
			return false;
		}
		HWND hwnd = glfwGetWin32Window(mWindow);
		if (!hwnd || !IsWindow(hwnd)) {
			return false;
		}
		if (ownerHwnd) {
			HWND owner = static_cast<HWND>(ownerHwnd);
			if (!IsWindow(owner)) {
				return false;
			}
		}

		mEmbeddedInHost = true;
		SetWindowPos(hwnd, HWND_TOP, screenX, screenY, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
		ShowWindow(hwnd, SW_SHOWNA);
		return true;
	}

	void Window::refreshEmbeddedOverlay(void* ownerHwnd, int screenX, int screenY, int w, int h) const
	{
		if (!mEmbeddedInHost || !mWindow || w <= 0 || h <= 0) {
			return;
		}
		HWND hwnd = glfwGetWin32Window(mWindow);
		if (!hwnd || !IsWindow(hwnd)) {
			return;
		}
		if (ownerHwnd) {
			HWND owner = static_cast<HWND>(ownerHwnd);
			if (!IsWindow(owner)) {
				return;
			}
		}
		SetWindowPos(hwnd, HWND_TOP, screenX, screenY, w, h, SWP_SHOWWINDOW | SWP_NOACTIVATE);
	}

	void Window::detachFromHost()
	{
		if (!mEmbeddedInHost || !mWindow) {
			return;
		}

		glfwHideWindow(mWindow);
		mEmbeddedInHost = false;
	}
#endif
}
