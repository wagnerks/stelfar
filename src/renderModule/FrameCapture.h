#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "multithreading/Tasks.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::Render {
	// Deterministic frame grab for backend comparison: reads the exact image present() would
	// blit to the screen and writes it as a PNG. Works with a hidden or occluded window, so it
	// never depends on the window being visible or focused.
	// `path` is resolved against the content root unless it is already absolute.
	bool captureFrameToPng(const std::string& path);

	// The same image's pixels, RGBA8, top-down; none where it did not read.
	struct FramePixels {
		std::vector<uint8_t> rgba;
		int width = 0;
		int height = 0;
	};
	// It read into `into` between the device's frames, for a game that takes pictures as it goes: whoever asks waits for
	// nothing. `into` is filled once the handle is over, and not looked at before -- a task that runs after it cuts, writes or
	// shrinks it on a worker. The device's thread is held as long as it takes to copy the frame out.
	Tasks::Handle readFrame(std::shared_ptr<FramePixels> into);

	// Checksum of read-back pixels, so a caller can skip re-writing identical content and a
	// comparison script can spot a changed pass without loading every image.
	uint32_t crcOfPixels(const std::vector<uint8_t>& rgba);

	// RGBA8, top-down, as a PNG: its bytes (none where the pixels are too few), or a file of them. Any thread; a whole frame
	// takes a good part of a second.
	std::vector<uint8_t> encodePng(const std::vector<uint8_t>& rgba, int width, int height);
	bool writePng(const std::string& path, const std::vector<uint8_t>& rgba, int width, int height);
}
