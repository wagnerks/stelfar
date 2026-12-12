#include "renderModule/PictureMeasure.h"

#include <algorithm>
#include <cmath>
#include <vector>

#include "core/Params.h"

namespace SFE::Render::PictureMeasure {
	namespace {
		float& kShare = Params::value("Geometry", "measureShare", 0.25f, { .help = "How much of a pixel's cover or colour a "
			"far form's picture (an impostor's, a model's voxels') may differ from its triangles' by and still show as the "
			"same: what it strays by is the scale at which every square of the two differs by no more (renderModule/"
			"PictureMeasure.h), judged then as the triangles' own errors are. Less: far forms where they differ in colour or "
			"in what they cover only further off; an edge moved strays by as much whatever this is. A model's voxels take it "
			"as they are made (the cache made again with it).", .min = 0.05f, .max = 0.9f });
	}

	void gather(const std::span<const float> difference, const uint32_t side, const std::span<float, kScales> most) {
		if (side == 0 || difference.size() < size_t{ side } * side * 4) {
			return;
		}
		// Each scale's squares' sums from the last's, four to one.
		std::vector<float> sums(difference.begin(), difference.begin() + static_cast<std::ptrdiff_t>(size_t{ side } * side * 4));
		uint32_t n = side;
		float area = 1.f;
		for (uint32_t scale = 0; scale < kScales && n > 0; ++scale) {
			float largest = 0.f;
			for (const float s : std::span<const float>(sums.data(), size_t{ n } * n * 4)) {
				largest = (std::max)(largest, std::fabs(s) / area);
			}
			most[scale] = (std::max)(most[scale], largest);
			if (n == 1) {
				break;
			}
			const uint32_t half = n / 2;
			std::vector<float> next(size_t{ half } * half * 4, 0.f);
			for (uint32_t y = 0; y < half; ++y) {
				for (uint32_t x = 0; x < half; ++x) {
					for (uint32_t c = 0; c < 4; ++c) {
						next[(size_t{ y } * half + x) * 4 + c] = sums[(size_t{ 2 * y } * n + 2 * x) * 4 + c] + sums[(size_t{ 2 * y } * n + 2 * x + 1) * 4 + c]
							+ sums[(size_t{ 2 * y + 1 } * n + 2 * x) * 4 + c] + sums[(size_t{ 2 * y + 1 } * n + 2 * x + 1) * 4 + c];
					}
				}
			}
			sums = std::move(next);
			n = half;
			area *= 4.f;
		}
	}

	float straysBy(const std::span<const float, kScales> most, const float texel, const float share) {
		uint32_t last = kScales;
		for (uint32_t scale = 0; scale < kScales; ++scale) {
			if (most[scale] > share) {
				last = scale;
			}
		}
		if (last == kScales) {
			return texel * most[0];
		}
		return texel * static_cast<float>(1u << last) * most[last];
	}

	float share() {
		return kShare;
	}
}
