#include "TextureStreamingPlan.h"

#include <algorithm>

namespace AssetsModule::TextureStreaming {
	float pixelsPerUv(const float distance, const float nearest, const float pixelsPerMetre, const float metresPerUv, const float scale) {
		return pixelsPerMetre / (std::max)(distance, nearest) * metresPerUv * scale;
	}

	uint32_t levelFor(const Streamed& texture, const float texels) {
		if (!(texels > 0.f)) {
			return texture.tail;
		}
		const uint32_t side = (std::max)(texture.width, texture.height);
		uint32_t level = 0;
		while (level < texture.tail && static_cast<float>((std::max)(1u, side >> (level + 1))) >= texels) {
			++level;
		}
		return level;
	}

	namespace {
		// The two shares as one step, 0 to 2: from 2 down the unseen give way, from 1 down the seen.
		Fit fitAt(const float step) {
			return { std::clamp(step, 0.f, 1.f), std::clamp(step - 1.f, 0.f, 1.f) };
		}
		float stepOf(const Fit fit) {
			return fit.seen < 1.f ? (std::max)(0.f, fit.seen) : 1.f + std::clamp(fit.unseen, 0.f, 1.f);
		}
	}

	uint32_t wantedLevel(const Streamed& texture, const Fit fit) {
		if (texture.pinned) {
			return 0;
		}
		return (std::min)({ levelFor(texture, texture.held), levelFor(texture, texture.need * fit.unseen), levelFor(texture, texture.seen * fit.seen) });
	}

	uint64_t heldBytes(const Streamed& texture, const uint32_t first) {
		uint64_t bytes = 0;
		for (uint32_t level = first; level < texture.levels; ++level) {
			bytes += SFE::Render::imageBytes(texture.format, (std::max)(1u, texture.width >> level), (std::max)(1u, texture.height >> level));
		}
		return bytes;
	}

	Plan plan(const std::vector<Streamed>& textures, const PlanSettings& settings, const Fit last, const double now) {
		Plan out;
		// Each texture's bytes from each of its levels down, worked out once: the fit is tried at many.
		std::vector<std::vector<uint64_t>> from(textures.size());
		for (size_t i = 0; i < textures.size(); ++i) {
			const auto& texture = textures[i];
			auto& bytes = from[i];
			bytes.assign(texture.levels + 1, 0);
			for (uint32_t level = texture.levels; level-- > 0;) {
				bytes[level] = bytes[level + 1] + SFE::Render::imageBytes(texture.format, (std::max)(1u, texture.width >> level),
					(std::max)(1u, texture.height >> level));
			}
			out.held += bytes[(std::min)(texture.first, texture.levels)];
		}
		const auto held = [&](const size_t i, const uint32_t first) { return from[i][(std::min)(first, textures[i].levels)]; };
		const auto asked = [&](const float step) {
			const Fit fit = fitAt(step);
			uint64_t bytes = 0;
			for (size_t i = 0; i < textures.size(); ++i) {
				bytes += held(i, wantedLevel(textures[i], fit));
			}
			return bytes;
		};
		// The largest step whose asks are within `limit`: 2 where every need whole is, 0 where not even the tails are (the
		// asks at 0: every tail, the pinned whole). Halved toward it, as the asks only grow with the step; 25 halvings put
		// it within a texel in 16 million of a level's edge.
		const auto stepWithin = [&](const uint64_t limit) {
			if (asked(2.f) <= limit) {
				return 2.f;
			}
			float low = 0.f;
			float high = 2.f;
			for (int halving = 0; halving < 25; ++halving) {
				const float middle = 0.5f * (low + high);
				(asked(middle) <= limit ? low : high) = middle;
			}
			return low;
		};

		// The largest step whose asks fit, raised past the last plan's only as far as that fits well inside (lowerAt).
		const float lastStep = stepOf(last);
		float step = stepWithin(settings.budget);
		if (step > lastStep) {
			const auto well = static_cast<uint64_t>(static_cast<double>(settings.budget) * settings.lowerAt);
			step = (std::max)(lastStep, stepWithin(well));
		}
		const Fit fit = fitAt(step);
		out.fit = fit;
		out.asked = asked(step);

		size_t busy = 0;
		std::vector<Change> finer;
		std::vector<Change> coarser;
		for (size_t i = 0; i < textures.size(); ++i) {
			const auto& texture = textures[i];
			if (texture.busy) {
				++busy;
				continue;
			}
			const uint32_t want = wantedLevel(texture, fit);
			if (want < texture.first) {
				finer.push_back({ i, want });
			}
			else if (want > texture.first) {
				coarser.push_back({ i, want });
			}
		}
		size_t room = settings.maxChanges > busy ? settings.maxChanges - busy : 0;
		// The longest unasked let go of first; the finer read the most levels short of what is asked first, then by need.
		std::stable_sort(coarser.begin(), coarser.end(), [&](const Change& a, const Change& b) {
			return textures[a.texture].wanted < textures[b.texture].wanted;
		});
		std::stable_sort(finer.begin(), finer.end(), [&](const Change& a, const Change& b) {
			const uint32_t shortA = textures[a.texture].first - a.first;
			const uint32_t shortB = textures[b.texture].first - b.first;
			return shortA != shortB ? shortA > shortB : textures[a.texture].need > textures[b.texture].need;
		});
		uint64_t adding = 0;
		for (const auto& change : finer) {
			adding += held(change.texture, change.first) - held(change.texture, textures[change.texture].first);
		}

		// Let go of: what has not been asked for in keepSeconds, and as much more as the finer ones need room for.
		uint64_t after = out.held;
		for (const auto& change : coarser) {
			if (room == 0) {
				break;
			}
			const auto& texture = textures[change.texture];
			const bool stale = now - texture.wanted >= settings.keepSeconds;
			if (!stale && after + adding <= settings.budget) {
				continue;
			}
			out.changes.push_back(change);
			after -= held(change.texture, texture.first) - held(change.texture, change.first);
			--room;
		}
		// Read: each that fits with what is held after the drops, the pinned whatever, and what is held for a reader of its own
		// as far as that takes.
		for (auto change : finer) {
			if (room == 0) {
				break;
			}
			const auto& texture = textures[change.texture];
			uint64_t more = held(change.texture, change.first) - held(change.texture, texture.first);
			if (!texture.pinned && after + more > settings.budget) {
				change.first = levelFor(texture, texture.held);
				if (change.first >= texture.first) {
					continue;
				}
				more = held(change.texture, change.first) - held(change.texture, texture.first);
			}
			out.changes.push_back(change);
			after += more;
			--room;
		}
		return out;
	}
}
