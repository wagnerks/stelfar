#include "renderModule/Scatter.h"

#include <atomic>
#include <mutex>

#include "core/Params.h"
#include "core/WorldState.h"
#include "logsModule/logger.h"
#include "renderModule/ScatterRules.h"

namespace SFE::Render::Scatter {
	namespace {
		// A thing 0.6 metres tall (a clump of grass) at the default camera's 45 degrees: drawn to 90 metres, whole to 30.
		float& kReachPixels = Params::value("Scatter", "reachPixels", 8.7f,
			{ .help = "Pixels tall on a screen 1080 lines high below which a scattered thing is gone (the size its kind is seen as).", .min = 2.f, .max = 40.f });
		float& kFullPixels = Params::value("Scatter", "fullPixels", 26.f,
			{ .help = "Pixels tall on a screen 1080 lines high below which fewer of a kind stand for the rest, each grown for them.", .min = 5.f, .max = 120.f });
		float& kFadeFrom = Params::value("Scatter", "fadeFrom", 0.73f,
			{ .help = "The share of its reach from which a scattered thing shrinks away towards it.", .min = 0.3f, .max = 0.98f });
		// A model of cards' levels (ScatterRules::cardLevel): every card, its biggest alone, its fewest, by how tall it looks.
		// A card is a triangle of its own, and its three vertices cost as much far off as near: a meadow at 4K was 5.5
		// million triangles, 0.27 ms a million.
		float& kCardsPixels = Params::value("Scatter", "cardsPixels", 40.f,
			{ .help = "Pixels tall on a screen 1080 lines high below which a model of cards is drawn by its biggest cards alone (cardShare of their area).", .min = 0.f, .max = 200.f });
		float& kFewestPixels = Params::value("Scatter", "fewestPixels", 24.f,
			{ .help = "Pixels tall below which a model of cards is drawn by its fewest (fewestShare of their area).", .min = 0.f, .max = 200.f });
		float& kCardShare = Params::value("Scatter", "cardShare", 0.45f,
			{ .help = "The share of a model's card area its biggest cards hold at its coarser level. Read as the models are loaded: a restart.", .min = 0.05f, .max = 1.f });
		float& kFewestShare = Params::value("Scatter", "fewestShare", 0.2f,
			{ .help = "The share of a model's card area its biggest cards hold at its coarsest level. Read as the models are loaded: a restart.", .min = 0.05f, .max = 1.f });
		float& kCardWiden = Params::value("Scatter", "cardWiden", 0.5f,
			{ .help = "How much of the area of the cards a coarser level leaves out its kept ones are widened to make up: 0 none, 1 all of it. Read as the models are loaded: a restart.", .min = 0.f, .max = 1.f });
		// Into a shadow cascade a thing goes only where it spans a few of its texels: a blade a fraction of a texel wide lays
		// only a few of the many it crosses.
		float& kShadowTexels = Params::value("Scatter", "shadowTexels", 12.f,
			{ .help = "A scattered thing's height in a shadow cascade's texels below which it casts nothing into it.", .min = 0.f, .max = 100.f });
		// A blade's shadow is as wide as it is, a fraction of a texel of all but the finest cascades: what a model of cards
		// lays in a map is its coverage, which its fewer cards, widened, lay as well, so in a map it goes coarser than the
		// eye's rule would take it for its height in texels.
		float& kShadowCardsTexels = Params::value("Scatter", "shadowCardsTexels", 40.f,
			{ .help = "A scattered thing's height in a shadow cascade's texels below which a model of cards casts by its biggest cards alone (cardShare of their area).", .min = 0.f, .max = 400.f });
		float& kShadowFewestTexels = Params::value("Scatter", "shadowFewestTexels", 24.f,
			{ .help = "Its height in a cascade's texels below which it casts by its fewest (fewestShare of their area).", .min = 0.f, .max = 400.f });
		float& kShadowFullTexels = Params::value("Scatter", "shadowFullTexels", 0.f,
			{ .help = "A scattered thing's height in a shadow cascade's texels below which fewer, widened, cast for the rest, as the eye thins them past fullPixels: a blade's shadow a fraction of a texel wide is its coverage, which fewer lay as well. 0: none thinned for the maps.", .min = 0.f, .max = 400.f });
		float& kShadowSeen = Params::value("Scatter", "shadowSeen", 0.3f,
			{ .help = "Metres round the eye's view a scattered thing's shadow, followed along the light to the ground, still counts in: the thing is drawn into the cascades drawn for this view. Below 0: every thing on a cascade's map.", .min = -1.f, .max = 5.f });
		// Into a shadow map a relief is cut no finer than the map holds: by the camera alone, the cascade a few metres round
		// the eye and those wider took the millimetre pieces cut for it, hundreds to one of the map's texels.
		float& kReliefShadowTexels = Params::value("Scatter", "reliefShadowTexels", 8.f,
			{ .help = "Texels of a shadow map a piece of a solid thing cut for its relief spans at least there, where the eye's cut is finer. 0: the eye's cut alone.", .min = 0.f, .max = 32.f });
		float& kPlacePerFrame = Params::value("Scatter", "placePerFrame", 32.f,
			{ .help = "The most chunks of scattered things placed on the GPU in a frame, the nearest first.", .min = 1.f, .max = 256.f });
		bool& kZones = Params::value("Scatter", "zones", false,
			{ .help = "The scattered things drawn in their zone's colour: every card blue, the biggest cyan, the fewest yellow, thinned orange, shrinking away red, on the skyline magenta.", .transient = true });
		// The line of the ground against the sky, past the things' reach: where a meadow's crest or a bare hill far off was
		// one smooth line.
		bool& kFarOn = Params::value("Scatter", "farOn", true, { .help = "The skyline layer's things drawn on the line of the ground against the sky past their reach." });
		float& kFarReach = Params::value("Scatter", "farReach", 900.f,
			{ .help = "Metres out to which the line of the ground against the sky gets things.", .min = 100.f, .max = 3000.f });
		float& kFarSpacing = Params::value("Scatter", "farSpacing", 0.012f,
			{ .help = "Metres between the far things' cells, a metre out: where the near ones start to shrink away, the finest lattice's.", .min = 0.002f, .max = 0.1f });
		float& kFarGrow = Params::value("Scatter", "farGrow", 1.6f,
			{ .help = "How many times its own size a far thing is for each metre of its lattice's spacing.", .min = 0.f, .max = 8.f });
		float& kFarGrowMost = Params::value("Scatter", "farGrowMost", 4.f,
			{ .help = "The most times its own size a far thing is grown.", .min = 1.f, .max = 16.f });
		float& kFarBelow = Params::value("Scatter", "farBelow", 1.f,
			{ .help = "How many of its own heights a far thing's top may be under the line of the ground against the sky and still be drawn, shrinking away to it.", .min = 0.f, .max = 4.f });
		float& kFarMove = Params::value("Scatter", "farMove", 2.f,
			{ .help = "Metres the eye moves before the line of the ground against the sky is worked out again.", .min = 0.25f, .max = 20.f });

		struct State {
			std::mutex mutex;
			std::vector<Layer> layers;
			bool taken = false;
			StandsOver standsOver;
			SkylineGrows grows;
			std::vector<std::vector<float>> sizes;
		};
		State& state() {
			static State s;
			// The layers a world's ground was given: the next one's are added before its renderer takes them.
			static const auto ofTheWorld = WorldState::by([] {
				taken(false);
				clear();
			});
			return s;
		}
		std::atomic<uint64_t> gChanges{ 0 };
		std::atomic<float> gPixelsPerMetre{ 0.f };
	}

	bool add(Layer layer) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		const char* why = s.taken ? "the renderer has taken the layers already" : layer.kinds.empty() ? "it has no kinds" : nullptr;
		for (const auto& held : s.layers) {
			if (!why && held.name == layer.name) {
				why = "its name is taken";
			}
		}
		if (why) {
			LogsModule::Logger::LOG_ERROR("Scatter: layer '%s' not added: %s", layer.name.c_str(), why);
			return false;
		}
		layer.spacing = (std::max)(layer.spacing, 0.05f);
		layer.perCell = (std::max)(layer.perCell, 1u);
		s.layers.push_back(std::move(layer));
		return true;
	}

	bool clear() {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		if (s.taken) {
			LogsModule::Logger::LOG_ERROR("Scatter: the layers not cleared: a renderer holds them");
			return false;
		}
		s.layers.clear();
		s.sizes.clear();
		s.standsOver = {};
		s.grows = {};
		++gChanges;
		return true;
	}

	std::vector<Layer> layers() {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		return s.layers;
	}

	void setSpacing(const std::string& name, const float spacing) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		for (auto& layer : s.layers) {
			if (layer.name == name && layer.spacing != (std::max)(spacing, 0.05f)) {
				layer.spacing = (std::max)(spacing, 0.05f);
				++gChanges;
			}
		}
	}

	void placeAgain() {
		++gChanges;
	}

	uint64_t changes() {
		return gChanges.load();
	}

	void skyline(StandsOver standsOver, SkylineGrows grows) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		s.standsOver = std::move(standsOver);
		s.grows = std::move(grows);
	}

	StandsOver standsOver() {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		return s.standsOver;
	}

	SkylineGrows skylineGrows() {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		return s.grows;
	}

	Reach reach(const std::string& name, const size_t kind) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		const float ppu = gPixelsPerMetre.load();
		for (size_t l = 0; l < s.layers.size(); ++l) {
			if (s.layers[l].name != name || kind >= s.layers[l].kinds.size()) {
				continue;
			}
			const auto& k = s.layers[l].kinds[kind];
			const float size = k.size > 0.f ? k.size : l < s.sizes.size() && kind < s.sizes[l].size() ? s.sizes[l][kind] : 0.f;
			Reach out;
			out.reach = ScatterRules::metresAt(size * k.stands, ppu, kReachPixels);
			out.full = (std::min)(ScatterRules::metresAt(size, ppu, kFullPixels), out.reach);
			out.fadeFrom = out.reach * kFadeFrom;
			return out;
		}
		return {};
	}

	Numbers numbers() {
		Numbers n;
		n.reachPixels = kReachPixels;
		n.fullPixels = kFullPixels;
		n.fadeFrom = std::clamp(kFadeFrom, 0.f, 0.999f);
		n.cardsPixels = (std::max)(kCardsPixels, 0.f);
		n.fewestPixels = std::clamp(kFewestPixels, 0.f, n.cardsPixels);
		n.cardShare = std::clamp(kCardShare, 0.05f, 1.f);
		n.fewestShare = std::clamp(kFewestShare, 0.05f, n.cardShare);
		n.cardWiden = std::clamp(kCardWiden, 0.f, 1.f);
		n.shadowTexels = (std::max)(kShadowTexels, 0.f);
		n.shadowCardsTexels = (std::max)(kShadowCardsTexels, 0.f);
		n.shadowFewestTexels = std::clamp(kShadowFewestTexels, 0.f, n.shadowCardsTexels);
		n.shadowFullTexels = (std::max)(kShadowFullTexels, 0.f);
		n.shadowSeen = kShadowSeen;
		n.reliefShadowTexels = (std::max)(kReliefShadowTexels, 0.f);
		n.placePerFrame = (std::max)(kPlacePerFrame, 1.f);
		n.zones = kZones;
		n.farOn = kFarOn;
		n.farReach = kFarReach;
		n.farSpacing = kFarSpacing;
		n.farGrow = kFarGrow;
		n.farGrowMost = (std::max)(kFarGrowMost, 1.f);
		n.farBelow = kFarBelow;
		n.farMove = (std::max)(kFarMove, 0.05f);
		return n;
	}

	void showZones(const bool on) {
		kZones = on;
	}

	void measured(std::vector<std::vector<float>> sizes) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		s.sizes = std::move(sizes);
	}

	void screen(const float pixelsPerMetre) {
		gPixelsPerMetre.store(pixelsPerMetre);
	}

	void taken(const bool holding) {
		auto& s = state();
		std::lock_guard lock(s.mutex);
		s.taken = holding;
	}
}

namespace SFE::Render::ScatterRules {
	namespace {
		// The card each vertex is of, by one vertex of it: those of the triangles joined by a shared vertex.
		std::vector<uint32_t> cardsOf(const std::vector<uint32_t>& indices, const size_t vertices) {
			std::vector<uint32_t> parent(vertices);
			for (uint32_t i = 0; i < parent.size(); ++i) {
				parent[i] = i;
			}
			const auto root = [&](uint32_t v) {
				while (parent[v] != v) {
					v = parent[v] = parent[parent[v]];
				}
				return v;
			};
			for (size_t t = 0; t + 2 < indices.size(); t += 3) {
				const uint32_t a = root(indices[t]);
				parent[root(indices[t + 1])] = a;
				parent[root(indices[t + 2])] = a;
			}
			for (uint32_t i = 0; i < parent.size(); ++i) {
				parent[i] = root(i);
			}
			return parent;
		}
	}

	std::vector<std::array<float, 2>> cardFeet(const std::vector<uint32_t>& indices, const std::vector<std::array<float, 3>>& positions) {
		const auto card = cardsOf(indices, positions.size());
		std::vector<float> lowest(positions.size(), 1e30f);
		std::vector<float> highest(positions.size(), -1e30f);
		for (size_t v = 0; v < positions.size(); ++v) {
			lowest[card[v]] = (std::min)(lowest[card[v]], positions[v][1]);
			highest[card[v]] = (std::max)(highest[card[v]], positions[v][1]);
		}
		std::vector<std::array<float, 3>> sums(positions.size(), { 0.f, 0.f, 0.f });
		for (size_t v = 0; v < positions.size(); ++v) {
			const auto c = card[v];
			if (positions[v][1] <= lowest[c] + 0.02f * (highest[c] - lowest[c])) {
				sums[c] = { sums[c][0] + positions[v][0], sums[c][1] + positions[v][2], sums[c][2] + 1.f };
			}
		}
		std::vector<std::array<float, 2>> feet(positions.size());
		for (size_t v = 0; v < positions.size(); ++v) {
			const auto& sum = sums[card[v]];
			feet[v] = { sum[0] / sum[2], sum[1] / sum[2] };
		}
		return feet;
	}

	CardLevel cardLevel(const std::vector<uint32_t>& indices, const std::vector<std::array<float, 3>>& positions, const float share, const float widen) {
		const auto parent = cardsOf(indices, positions.size());
		const auto root = [&](const uint32_t v) { return parent[v]; };
		const size_t corners = indices.size() / 3 * 3;
		std::vector<float> area(parent.size(), 0.f);
		float total = 0.f;
		for (size_t t = 0; t < corners; t += 3) {
			const auto& p0 = positions[indices[t]];
			const auto& p1 = positions[indices[t + 1]];
			const auto& p2 = positions[indices[t + 2]];
			const float ex = p1[0] - p0[0], ey = p1[1] - p0[1], ez = p1[2] - p0[2];
			const float fx = p2[0] - p0[0], fy = p2[1] - p0[1], fz = p2[2] - p0[2];
			const float cx = ey * fz - ez * fy, cy = ez * fx - ex * fz, cz = ex * fy - ey * fx;
			const float a = 0.5f * std::sqrt(cx * cx + cy * cy + cz * cz);
			area[root(indices[t])] += a;
			total += a;
		}
		std::vector<uint32_t> cards;
		for (uint32_t v = 0; v < parent.size(); ++v) {
			if (root(v) == v && area[v] > 0.f) {
				cards.push_back(v);
			}
		}
		std::stable_sort(cards.begin(), cards.end(), [&](const uint32_t a, const uint32_t b) { return area[a] > area[b]; });
		std::vector<bool> keep(parent.size(), false);
		float kept = 0.f;
		for (const auto card : cards) {
			if (kept >= share * total) {
				break;
			}
			keep[card] = true;
			kept += area[card];
		}
		const float wide = 1.f + std::clamp(widen, 0.f, 1.f) * (kept > 0.f ? total / kept - 1.f : 0.f);
		// Each kept card's middle, and the spread of its points about it (xx, xy, xz, yy, yz, zz), by its root.
		std::vector<std::array<float, 3>> middle(parent.size(), { 0.f, 0.f, 0.f });
		std::vector<std::array<float, 6>> spread(parent.size(), { 0.f, 0.f, 0.f, 0.f, 0.f, 0.f });
		std::vector<float> points(parent.size(), 0.f);
		for (uint32_t v = 0; v < parent.size(); ++v) {
			const uint32_t r = root(v);
			if (keep[r]) {
				const auto& p = positions[v];
				middle[r] = { middle[r][0] + p[0], middle[r][1] + p[1], middle[r][2] + p[2] };
				points[r] += 1.f;
			}
		}
		for (uint32_t v = 0; v < parent.size(); ++v) {
			if (keep[v] && root(v) == v) {
				for (auto& c : middle[v]) {
					c /= points[v];
				}
			}
		}
		for (uint32_t v = 0; v < parent.size(); ++v) {
			const uint32_t r = root(v);
			if (keep[r]) {
				const auto& p = positions[v];
				const float dx = p[0] - middle[r][0], dy = p[1] - middle[r][1], dz = p[2] - middle[r][2];
				auto& s = spread[r];
				s = { s[0] + dx * dx, s[1] + dx * dy, s[2] + dx * dz, s[3] + dy * dy, s[4] + dy * dz, s[5] + dz * dz };
			}
		}
		// The long axis: the spread's leading direction, by power iteration from straight up (a blade stands).
		const auto axisOf = [&](const uint32_t r) {
			const auto& s = spread[r];
			std::array<float, 3> x{ 0.f, 1.f, 0.f };
			for (int i = 0; i < 32; ++i) {
				const std::array<float, 3> y{ s[0] * x[0] + s[1] * x[1] + s[2] * x[2], s[1] * x[0] + s[3] * x[1] + s[4] * x[2],
					s[2] * x[0] + s[4] * x[1] + s[5] * x[2] };
				const float length = std::sqrt(y[0] * y[0] + y[1] * y[1] + y[2] * y[2]);
				if (length <= 1e-12f) {
					break;
				}
				x = { y[0] / length, y[1] / length, y[2] / length };
			}
			return x;
		};
		CardLevel out;
		constexpr uint32_t kNone = 0xffffffffu;
		std::vector<uint32_t> slot(parent.size(), kNone);
		std::vector<std::array<float, 3>> axes(parent.size());
		std::vector<bool> axisDone(parent.size(), false);
		for (size_t t = 0; t < corners; t += 3) {
			if (!keep[root(indices[t])]) {
				continue;
			}
			for (size_t k = 0; k < 3; ++k) {
				const uint32_t v = indices[t + k];
				if (slot[v] == kNone) {
					const uint32_t r = root(v);
					if (!axisDone[r]) {
						axes[r] = axisOf(r);
						axisDone[r] = true;
					}
					const auto& p = positions[v];
					const auto& m = middle[r];
					const auto& x = axes[r];
					const float d[3] = { p[0] - m[0], p[1] - m[1], p[2] - m[2] };
					const float along = d[0] * x[0] + d[1] * x[1] + d[2] * x[2];
					std::array<float, 3> at{};
					for (size_t c = 0; c < 3; ++c) {
						at[c] = m[c] + along * x[c] + wide * (d[c] - along * x[c]);
					}
					slot[v] = static_cast<uint32_t>(out.from.size());
					out.from.push_back(v);
					out.at.push_back(at);
				}
				out.indices.push_back(slot[v]);
			}
		}
		return out;
	}
}
