#pragma once

#include <cstddef>
#include <cstdint>

#include "rhi/RenderHardwareInterface.h"

// The device's own temporal upscaler (RenderHardwareInterface::upscaler, cmdUpscale): what one call of it takes, and how
// the way it draws up is picked for a render's size.
namespace SFE::Render {
	struct UpscaleDesc {
		// This frame at the render's size, in linear light (before the tonemap).
		TextureHandle color;
		// Its depth as rasterized: reversed, the nearer the larger, 0 where nothing was drawn.
		TextureHandle depth;
		// RG16F or RG32F at the render's size: for each pixel, where what it shows was the frame before less where it is
		// now, in render pixels, the sky's by the camera's turn too, with no jitter in it.
		TextureHandle motion;
		// Written: the picture at the output's size, in linear light as `color` (made with TextureUsage::Storage).
		TextureHandle output;
		uint32_t renderWidth = 0;
		uint32_t renderHeight = 0;
		uint32_t outputWidth = 0;
		uint32_t outputHeight = 0;
		// This frame's jitter in render pixels: a point at uv u drawn at u + jitter / the render's size.
		float jitterX = 0.f;
		float jitterY = 0.f;
		// Nothing kept from the frames before: a cut, or the pictures started again.
		bool reset = false;
		// Milliseconds since the frame before.
		float frameMs = 16.7f;
		// Which of the device's own models draws up, where it has several (DLSS: its preset, 11 for K, 13 for M); 0 the one
		// the device picks for the way it draws up.
		uint32_t model = 0;
	};

	// A way the upscaler draws up to an output: the render size it is made for, and the least and the most it takes
	// (the same where it takes only that one).
	struct UpscaleMode {
		uint32_t bestWidth = 0;
		uint32_t bestHeight = 0;
		uint32_t leastWidth = 0;
		uint32_t leastHeight = 0;
		uint32_t mostWidth = 0;
		uint32_t mostHeight = 0;
	};

	// Of `modes`, the one that takes a render `width` x `height` and is made for the width nearest it; -1 where none takes
	// it (a mode the device does not have is all zeros).
	inline int upscaleModeFor(const UpscaleMode* modes, const size_t count, const uint32_t width, const uint32_t height) {
		int found = -1;
		uint32_t nearest = UINT32_MAX;
		for (size_t i = 0; i < count; ++i) {
			const auto& mode = modes[i];
			if (mode.bestWidth == 0 || width < mode.leastWidth || width > mode.mostWidth || height < mode.leastHeight
				|| height > mode.mostHeight) {
				continue;
			}
			const uint32_t apart = width > mode.bestWidth ? width - mode.bestWidth : mode.bestWidth - width;
			if (apart < nearest) {
				nearest = apart;
				found = static_cast<int>(i);
			}
		}
		return found;
	}
}
