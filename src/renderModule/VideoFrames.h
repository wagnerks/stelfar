#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace SFE::Render::VideoFrames {
	// A video at a steady pace made of the frames drawn at the game's own: each drawn frame stands for the time since the
	// one before, so it fills as many of the video's frames as come due in that time -- none when the game draws faster
	// than the video goes, one, or more (the same picture again) when a frame took longer. So the video plays at the
	// game's real speed whatever it drew at.
	struct Clock {
		double fps = 30.0;
		double seconds = 0.0; // of the game's time since the first frame was taken
		uint64_t written = 0; // the video's frames so far
	};

	// How many of the video's frames the frame drawn `dt` seconds after the last one fills (the first frame drawn fills
	// the first of them).
	inline uint32_t due(Clock& clock, double dt) {
		if (clock.written == 0) {
			clock.written = 1;
			return 1;
		}
		clock.seconds += (std::max)(dt, 0.0);
		const auto upTo = static_cast<uint64_t>(std::floor(clock.seconds * clock.fps + 1e-9)) + 1;
		const uint64_t more = upTo > clock.written ? upTo - clock.written : 0;
		clock.written += more;
		return static_cast<uint32_t>(more);
	}

	// The video's size for a picture `width` by `height` drawn at `scale` of it: even both ways, as an H.264 encoder takes
	// them, and no bigger than the picture.
	inline void sizeOf(int width, int height, float scale, int& outWidth, int& outHeight) {
		const float s = std::clamp(scale, 0.05f, 1.f);
		outWidth = (std::max)(2, static_cast<int>(std::lround(static_cast<float>(width) * s)) & ~1);
		outHeight = (std::max)(2, static_cast<int>(std::lround(static_cast<float>(height) * s)) & ~1);
		outWidth = (std::min)(outWidth, width & ~1);
		outHeight = (std::min)(outHeight, height & ~1);
	}

	// The picture (RGBA8, top-down, `width` by `height`) as the video's frame: `outWidth` by `outHeight`, each of its
	// pixels the mean of the picture's under it, in the encoder's order (B, G, R, X), top-down.
	inline void shrink(const std::vector<uint8_t>& rgba, int width, int height, int outWidth, int outHeight, std::vector<uint8_t>& bgrx) {
		bgrx.assign(static_cast<size_t>(outWidth) * static_cast<size_t>(outHeight) * 4u, 0);
		if (width <= 0 || height <= 0 || rgba.size() < static_cast<size_t>(width) * static_cast<size_t>(height) * 4u) {
			return;
		}
		for (int y = 0; y < outHeight; ++y) {
			const int y0 = y * height / outHeight;
			const int y1 = (std::max)(y0 + 1, (y + 1) * height / outHeight);
			for (int x = 0; x < outWidth; ++x) {
				const int x0 = x * width / outWidth;
				const int x1 = (std::max)(x0 + 1, (x + 1) * width / outWidth);
				uint32_t sum[3] = { 0, 0, 0 };
				for (int yy = y0; yy < y1; ++yy) {
					const uint8_t* row = rgba.data() + (static_cast<size_t>(yy) * static_cast<size_t>(width) + static_cast<size_t>(x0)) * 4u;
					for (int xx = x0; xx < x1; ++xx, row += 4) {
						sum[0] += row[0];
						sum[1] += row[1];
						sum[2] += row[2];
					}
				}
				const uint32_t n = static_cast<uint32_t>((x1 - x0) * (y1 - y0));
				uint8_t* out = bgrx.data() + (static_cast<size_t>(y) * static_cast<size_t>(outWidth) + static_cast<size_t>(x)) * 4u;
				out[0] = static_cast<uint8_t>((sum[2] + n / 2) / n);
				out[1] = static_cast<uint8_t>((sum[1] + n / 2) / n);
				out[2] = static_cast<uint8_t>((sum[0] + n / 2) / n);
				out[3] = 255;
			}
		}
	}
}
