#pragma once

#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "renderModule/VideoFrames.h"

namespace SFE::Render {
	// A video file of frames given one by one: H.264 in an MP4 (Windows' Media Foundation; elsewhere none is made),
	// `width` by `height` (even), `fps` a second, about `kbps` kilobits a second. Frames are B, G, R, X, top-down.
	class VideoFile {
	public:
		VideoFile();
		~VideoFile();
		VideoFile(const VideoFile&) = delete;
		VideoFile& operator=(const VideoFile&) = delete;

		bool open(const std::string& path, int width, int height, double fps, uint32_t kbps);
		// The frame, standing for `times` of the video's frames in a row.
		bool write(const std::vector<uint8_t>& bgrx, uint32_t times = 1);
		// Finished and closed; whether it was written whole.
		bool close();
		const std::string& error() const { return mError; }
		uint64_t frames() const { return mFrames; }

	private:
		struct Native;
		std::unique_ptr<Native> mNative;
		int mWidth = 0;
		int mHeight = 0;
		double mFps = 30.0;
		uint64_t mFrames = 0;
		std::string mError;
	};

	// A video of what is drawn (the frame present() shows: Render::captureFrameToPng's), for a check to be seen moving.
	// start() begins one; the engine gives it each frame after the GPU has finished it (frame(), with the time it was
	// drawn over), and it reads back those it needs (VideoFrames::due: the video plays at the game's real speed) and
	// shrinks them; another thread encodes them, so the game is slowed only by the reading back. It stops by itself
	// after the seconds asked for, or at stop().
	class VideoRecorder {
	public:
		struct Options {
			std::string path = "video.mp4"; // under the application's root unless absolute
			float seconds = 5.f;
			float fps = 30.f;
			float scale = 0.5f;             // of the drawn picture's size
			uint32_t kbps = 4000;
		};

		static VideoRecorder& instance();
		~VideoRecorder();

		// What it says it began, or why it did not.
		std::string start(const Options& options);
		// Ends the one being made, the frames taken so far kept; what it says.
		std::string stop();
		// How far the one being made is, or how the last one ended.
		std::string status() const;
		bool recording() const;

		// Main thread, once a frame, the frame before finished on the GPU and `dt` seconds of the game's time after the
		// one before it.
		void frame(float dt);

	private:
		struct Shot {
			std::vector<uint8_t> bgrx;
			uint32_t times = 1;
		};
		void encode();
		void finish();

		mutable std::mutex mMutex;
		std::condition_variable mWake;
		std::deque<Shot> mQueue;
		std::thread mThread;
		Options mOptions;
		std::string mResolved;
		VideoFrames::Clock mClock;
		int mWidth = 0;
		int mHeight = 0;
		bool mRecording = false;
		bool mClosing = false;
		uint64_t mTaken = 0;
		std::string mLast = "no video made yet";
		std::vector<uint8_t> mPixels;
	};
}
