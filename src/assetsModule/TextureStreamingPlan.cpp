#include "TextureStreamingPlan.h"

#include <algorithm>

namespace AssetsModule::TextureStreaming {
	float pixelsPerUv(const float distance, const float nearest, const float pixelsPerMetre, const float metresPerUv, const float scale) {
		return pixelsPerMetre / (std::max)(distance, nearest) * metresPerUv * scale;
	}

	uint32_t wantedLevel(const Streamed& texture, const uint32_t bias) {
		if (texture.pinned) {
			return 0;
		}
		uint32_t level = texture.tail;
		if (texture.need > 0.f) {
			const uint32_t side = (std::max)(texture.width, texture.height);
			level = 0;
			while (level < texture.tail && static_cast<float>((std::max)(1u, side >> (level + 1))) >= texture.need) {
				++level;
			}
		}
		return (std::min)(texture.tail, level + bias);
	}

	uint64_t heldBytes(const Streamed& texture, const uint32_t first) {
		uint64_t bytes = 0;
		for (uint32_t level = first; level < texture.levels; ++level) {
			bytes += SFE::Render::imageBytes(texture.format, (std::max)(1u, texture.width >> level), (std::max)(1u, texture.height >> level));
		}
		return bytes;
	}

	Plan plan(const std::vector<Streamed>& textures, const PlanSettings& settings, const uint32_t lastBias, const double now) {
		Plan out;
		// Each texture's bytes from each of its levels down, worked out once: the bias is tried at several.
		std::vector<std::vector<uint64_t>> from(textures.size());
		uint32_t most = 0;
		for (size_t i = 0; i < textures.size(); ++i) {
			const auto& texture = textures[i];
			auto& bytes = from[i];
			bytes.assign(texture.levels + 1, 0);
			for (uint32_t level = texture.levels; level-- > 0;) {
				bytes[level] = bytes[level + 1] + SFE::Render::imageBytes(texture.format, (std::max)(1u, texture.width >> level),
					(std::max)(1u, texture.height >> level));
			}
			most = (std::max)(most, texture.tail);
			out.held += bytes[(std::min)(texture.first, texture.levels)];
		}
		const auto held = [&](const size_t i, const uint32_t first) { return from[i][(std::min)(first, textures[i].levels)]; };
		const auto asked = [&](const uint32_t bias) {
			uint64_t bytes = 0;
			for (size_t i = 0; i < textures.size(); ++i) {
				bytes += held(i, wantedLevel(textures[i], bias));
			}
			return bytes;
		};

		// The finest bias whose asks fit, made finer than the last plan's only as far as that fits well inside (lowerAt).
		uint32_t bias = 0;
		uint64_t bytes = asked(0);
		while (bytes > settings.budget && bias < most) {
			bytes = asked(++bias);
		}
		if (bias < lastBias) {
			uint32_t kept = (std::min)(lastBias, most);
			uint64_t keptBytes = asked(kept);
			while (kept > bias) {
				const uint64_t finer = asked(kept - 1);
				if (static_cast<double>(finer) > static_cast<double>(settings.budget) * settings.lowerAt) {
					break;
				}
				--kept;
				keptBytes = finer;
			}
			bias = kept;
			bytes = keptBytes;
		}
		out.bias = bias;
		out.asked = bytes;

		size_t busy = 0;
		std::vector<Change> finer;
		std::vector<Change> coarser;
		for (size_t i = 0; i < textures.size(); ++i) {
			const auto& texture = textures[i];
			if (texture.busy) {
				++busy;
				continue;
			}
			const uint32_t want = wantedLevel(texture, bias);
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
		// Read: each that fits with what is held after the drops, the pinned whatever.
		for (const auto& change : finer) {
			if (room == 0) {
				break;
			}
			const auto& texture = textures[change.texture];
			const uint64_t more = held(change.texture, change.first) - held(change.texture, texture.first);
			if (!texture.pinned && after + more > settings.budget) {
				continue;
			}
			out.changes.push_back(change);
			after += more;
			--room;
		}
		return out;
	}
}
