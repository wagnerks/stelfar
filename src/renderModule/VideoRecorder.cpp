#include "VideoRecorder.h"

#include <cmath>
#include <cstdio>
#include <filesystem>

#include "core/Engine.h"
#include "core/FileSystem.h"
#include "logsModule/logger.h"
#include "rhi/RenderHardwareInterface.h"
#include "renderModule/DeviceThread.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <wrl/client.h>
#endif

namespace SFE::Render {
#ifdef _WIN32
	// Media Foundation's sink writer: RGB32 in, H.264 out in an MP4, its colour converter and encoder found by itself
	// (the GPU's where it has one). Media Foundation started for each file, on the thread that writes it.
	struct VideoFile::Native {
		Microsoft::WRL::ComPtr<IMFSinkWriter> writer;
		DWORD stream = 0;
		bool started = false;
		bool com = false;
	};

	namespace {
		std::string failed(const char* what, HRESULT hr) {
			char text[160];
			std::snprintf(text, sizeof(text), "%s failed (0x%08lx)", what, static_cast<unsigned long>(hr));
			return text;
		}
	}

	VideoFile::VideoFile() : mNative(std::make_unique<Native>()) {}

	VideoFile::~VideoFile() {
		close();
	}

	bool VideoFile::open(const std::string& path, int width, int height, double fps, uint32_t kbps) {
		mWidth = width;
		mHeight = height;
		mFps = fps > 0.0 ? fps : 30.0;
		mFrames = 0;
		if (width <= 0 || height <= 0 || (width & 1) || (height & 1)) {
			mError = "its size is not even";
			return false;
		}
		// Linked to be loaded by the first call of them (src/CMakeLists.txt), which would crash without them.
		if (!LoadLibraryW(L"MFPlat.DLL") || !LoadLibraryW(L"MFReadWrite.dll")) {
			mError = "this Windows has no Media Foundation";
			return false;
		}
		auto& n = *mNative;
		n.com = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
		HRESULT hr = MFStartup(MF_VERSION);
		if (FAILED(hr)) {
			mError = failed("MFStartup", hr);
			return false;
		}
		n.started = true;
		std::error_code ec;
		const std::filesystem::path out(path);
		if (out.has_parent_path()) {
			std::filesystem::create_directories(out.parent_path(), ec);
		}
		std::filesystem::remove(out, ec);

		Microsoft::WRL::ComPtr<IMFAttributes> attributes;
		MFCreateAttributes(&attributes, 2);
		attributes->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, TRUE);
		attributes->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
		hr = MFCreateSinkWriterFromURL(out.wstring().c_str(), nullptr, attributes.Get(), &n.writer);
		if (FAILED(hr)) {
			mError = failed("MFCreateSinkWriterFromURL", hr);
			return false;
		}
		const auto rate = static_cast<UINT32>(std::lround(mFps * 1000.0));
		const auto shape = [&](IMFMediaType* type, const GUID& subtype) {
			type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
			type->SetGUID(MF_MT_SUBTYPE, subtype);
			type->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
			MFSetAttributeSize(type, MF_MT_FRAME_SIZE, static_cast<UINT32>(width), static_cast<UINT32>(height));
			MFSetAttributeRatio(type, MF_MT_FRAME_RATE, rate, 1000);
			MFSetAttributeRatio(type, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
		};
		Microsoft::WRL::ComPtr<IMFMediaType> coded;
		MFCreateMediaType(&coded);
		shape(coded.Get(), MFVideoFormat_H264);
		coded->SetUINT32(MF_MT_AVG_BITRATE, kbps * 1000u);
		hr = n.writer->AddStream(coded.Get(), &n.stream);
		if (FAILED(hr)) {
			mError = failed("AddStream (H.264)", hr);
			return false;
		}
		Microsoft::WRL::ComPtr<IMFMediaType> given;
		MFCreateMediaType(&given);
		shape(given.Get(), MFVideoFormat_RGB32);
		// Top-down rows, as they are given (RGB's own default is bottom-up).
		given->SetUINT32(MF_MT_DEFAULT_STRIDE, static_cast<UINT32>(width * 4));
		hr = n.writer->SetInputMediaType(n.stream, given.Get(), nullptr);
		if (FAILED(hr)) {
			mError = failed("SetInputMediaType (RGB32)", hr);
			return false;
		}
		hr = n.writer->BeginWriting();
		if (FAILED(hr)) {
			mError = failed("BeginWriting", hr);
			return false;
		}
		return true;
	}

	bool VideoFile::write(const std::vector<uint8_t>& bgrx, uint32_t times) {
		auto& n = *mNative;
		const size_t bytes = static_cast<size_t>(mWidth) * static_cast<size_t>(mHeight) * 4u;
		if (!n.writer || bgrx.size() < bytes || times == 0) {
			return false;
		}
		Microsoft::WRL::ComPtr<IMFMediaBuffer> buffer;
		HRESULT hr = MFCreateMemoryBuffer(static_cast<DWORD>(bytes), &buffer);
		if (FAILED(hr)) {
			mError = failed("MFCreateMemoryBuffer", hr);
			return false;
		}
		BYTE* data = nullptr;
		buffer->Lock(&data, nullptr, nullptr);
		MFCopyImage(data, mWidth * 4, bgrx.data(), mWidth * 4, static_cast<DWORD>(mWidth * 4), static_cast<DWORD>(mHeight));
		buffer->Unlock();
		buffer->SetCurrentLength(static_cast<DWORD>(bytes));
		Microsoft::WRL::ComPtr<IMFSample> sample;
		MFCreateSample(&sample);
		sample->AddBuffer(buffer.Get());
		const auto at = [this](uint64_t frame) { return static_cast<LONGLONG>(std::llround(static_cast<double>(frame) * 1e7 / mFps)); };
		sample->SetSampleTime(at(mFrames));
		sample->SetSampleDuration(at(mFrames + times) - at(mFrames));
		hr = n.writer->WriteSample(n.stream, sample.Get());
		if (FAILED(hr)) {
			mError = failed("WriteSample", hr);
			return false;
		}
		mFrames += times;
		return true;
	}

	bool VideoFile::close() {
		auto& n = *mNative;
		bool whole = true;
		if (n.writer) {
			const HRESULT hr = n.writer->Finalize();
			if (FAILED(hr)) {
				mError = failed("Finalize", hr);
				whole = false;
			}
			n.writer.Reset();
		}
		else {
			whole = false;
		}
		if (n.started) {
			MFShutdown();
			n.started = false;
		}
		if (n.com) {
			CoUninitialize();
			n.com = false;
		}
		return whole;
	}
#else
	struct VideoFile::Native {};
	VideoFile::VideoFile() : mNative(std::make_unique<Native>()) {}
	VideoFile::~VideoFile() = default;
	bool VideoFile::open(const std::string&, int, int, double, uint32_t) {
		mError = "videos are made on Windows only (Media Foundation)";
		return false;
	}
	bool VideoFile::write(const std::vector<uint8_t>&, uint32_t) { return false; }
	bool VideoFile::close() { return false; }
#endif

	VideoRecorder& VideoRecorder::instance() {
		static VideoRecorder recorder;
		return recorder;
	}

	VideoRecorder::~VideoRecorder() {
		finish();
		if (mThread.joinable()) {
			mThread.join();
		}
	}

	std::string VideoRecorder::start(const Options& options) {
		{
			std::lock_guard lock(mMutex);
			if (mRecording || mClosing) {
				return "already making one: " + mResolved;
			}
		}
		if (mThread.joinable()) {
			mThread.join();
		}
		const std::filesystem::path requested(options.path.empty() ? std::string("video.mp4") : options.path);
		std::lock_guard lock(mMutex);
		mOptions = options;
		mOptions.fps = std::clamp(options.fps, 1.f, 120.f);
		mOptions.seconds = std::clamp(options.seconds, 0.1f, 600.f);
		mResolved = requested.is_absolute() ? requested.string() : (FileSystem::root() / requested).lexically_normal().string();
		mClock = VideoFrames::Clock{ mOptions.fps };
		mWidth = mHeight = 0;
		mTaken = 0;
		mQueue.clear();
		mRecording = true;
		mClosing = false;
		mLast = "recording";
		mThread = std::thread([this] { encode(); });
		char text[512];
		std::snprintf(text, sizeof(text), "recording %.1f s at %.0f frames a second, %.2f of the picture's size, %u kbit/s, to %s",
			mOptions.seconds, mOptions.fps, mOptions.scale, mOptions.kbps, mResolved.c_str());
		return text;
	}

	void VideoRecorder::finish() {
		std::lock_guard lock(mMutex);
		if (mRecording) {
			mRecording = false;
			mClosing = true;
		}
		mWake.notify_all();
	}

	std::string VideoRecorder::stop() {
		if (!recording()) {
			return "not recording; " + status();
		}
		finish();
		return "stopping: " + mResolved;
	}

	bool VideoRecorder::recording() const {
		std::lock_guard lock(mMutex);
		return mRecording;
	}

	std::string VideoRecorder::status() const {
		std::lock_guard lock(mMutex);
		char text[640];
		if (mRecording) {
			std::snprintf(text, sizeof(text), "recording: %llu of %llu frames, to %s", static_cast<unsigned long long>(mTaken),
				static_cast<unsigned long long>(std::llround(mOptions.seconds * mOptions.fps)), mResolved.c_str());
			return text;
		}
		if (mClosing) {
			std::snprintf(text, sizeof(text), "finishing: %zu frames left to encode, to %s", mQueue.size(), mResolved.c_str());
			return text;
		}
		return mLast;
	}

	void VideoRecorder::frame(float dt) {
		{
			std::lock_guard lock(mMutex);
			if (!mRecording) {
				return;
			}
		}
		const uint32_t times = VideoFrames::due(mClock, dt);
		if (times == 0) {
			return;
		}
		auto* rhi = Engine::instance() ? Engine::instance()->rhi() : nullptr;
		// Read where the device is (DeviceThread), queued after the frame before and not waited for: the main thread goes on
		// with the next frame's systems as it does unrecorded, so the video shows the frames as they come out then.
		DeviceThread::post([this, rhi, times] {
			{
				std::lock_guard lock(mMutex);
				if (!mRecording) {
					return;
				}
			}
			int width = 0;
			int height = 0;
			const bool read = rhi && rhi->readbackTexture(rhi->presentSourceTexture(), mPixels, width, height);
			if (!read || width <= 0 || height <= 0) {
				{
					std::lock_guard lock(mMutex);
					mLast = "stopped: the drawn frame could not be read back";
				}
				LogsModule::Logger::LOG_ERROR("VideoRecorder: the drawn frame could not be read back");
				finish();
				return;
			}
			Shot shot;
			shot.times = times;
			{
				std::lock_guard lock(mMutex);
				if (mWidth == 0) {
					VideoFrames::sizeOf(width, height, mOptions.scale, mWidth, mHeight);
				}
			}
			VideoFrames::shrink(mPixels, width, height, mWidth, mHeight, shot.bgrx);
			const auto most = static_cast<uint64_t>(std::llround(mOptions.seconds * mOptions.fps));
			bool done = false;
			{
				std::lock_guard lock(mMutex);
				const uint64_t room = most > mTaken ? most - mTaken : 0;
				shot.times = static_cast<uint32_t>((std::min)(static_cast<uint64_t>(shot.times), room));
				if (shot.times > 0) {
					mTaken += shot.times;
					mQueue.push_back(std::move(shot));
				}
				done = mTaken >= most;
			}
			mWake.notify_all();
			if (done) {
				finish();
			}
		}, "Video frame");
	}

	void VideoRecorder::encode() {
		VideoFile file;
		bool opened = false;
		bool broken = false;
		std::string path;
		for (;;) {
			Shot shot;
			int width = 0;
			int height = 0;
			{
				std::unique_lock lock(mMutex);
				mWake.wait(lock, [this] { return !mQueue.empty() || !mRecording; });
				if (mQueue.empty()) {
					break;
				}
				shot = std::move(mQueue.front());
				mQueue.pop_front();
				width = mWidth;
				height = mHeight;
				path = mResolved;
			}
			if (broken) {
				continue;
			}
			if (!opened) {
				opened = file.open(path, width, height, mOptions.fps, mOptions.kbps);
				if (!opened) {
					broken = true;
					continue;
				}
			}
			if (!file.write(shot.bgrx, shot.times)) {
				broken = true;
			}
		}
		const bool whole = opened && file.close() && !broken;
		std::error_code ec;
		const auto size = whole ? std::filesystem::file_size(path, ec) : 0;
		char text[720];
		if (whole) {
			std::snprintf(text, sizeof(text), "written: %s, %llu frames, %.1f s, %dx%d, %.1f MB", path.c_str(),
				static_cast<unsigned long long>(file.frames()), static_cast<double>(file.frames()) / mOptions.fps, mWidth, mHeight,
				static_cast<double>(size) / (1024.0 * 1024.0));
			LogsModule::Logger::LOG_INFO("VideoRecorder: %s", text);
		}
		else {
			std::snprintf(text, sizeof(text), "not written: %s (%s)", path.c_str(), opened || broken ? file.error().c_str() : "no frame was taken");
			LogsModule::Logger::LOG_ERROR("VideoRecorder: %s", text);
		}
		std::lock_guard lock(mMutex);
		mLast = text;
		mClosing = false;
	}
}
