#include "MeshStreamingPlan.h"

#include <algorithm>
#include <iterator>

#include "renderModule/LodRule.h"

namespace SFE::MeshStreaming {
	LevelOrder levelOrder(const std::vector<const std::vector<uint32_t>*>& levels, const size_t vertexCount) {
		LevelOrder order;
		order.places.assign(vertexCount, LevelOrder::kUnplaced);
		order.prefix.assign(levels.size(), 0);
		order.vertices.reserve(vertexCount);
		// The coarsest first: each level's vertices not placed yet after all the coarser ones' -- so a level's indices, and
		// every coarser level's, reach no further than the places made by the time it is done.
		for (size_t level = levels.size(); level-- > 0;) {
			if (levels[level]) {
				for (const uint32_t index : *levels[level]) {
					if (index < vertexCount && order.places[index] == LevelOrder::kUnplaced) {
						order.places[index] = static_cast<uint32_t>(order.vertices.size());
						order.vertices.push_back(index);
					}
				}
			}
			order.prefix[level] = static_cast<uint32_t>(order.vertices.size());
		}
		return order;
	}

	void remap(const LevelOrder& order, const std::vector<uint32_t>& indices, std::vector<uint32_t>& out) {
		out.reserve(out.size() + indices.size());
		for (const uint32_t index : indices) {
			const bool placed = index < order.places.size() && order.places[index] != LevelOrder::kUnplaced;
			out.push_back(placed ? order.places[index] : 0u);
		}
	}

	void FreeRanges::insert(const uint64_t first, const uint64_t count) {
		mByFirst.emplace(first, count);
		mByCount.emplace(count, first);
		mFree += count;
	}

	void FreeRanges::erase(const std::map<uint64_t, uint64_t>::iterator it) {
		const auto [from, to] = mByCount.equal_range(it->second);
		for (auto c = from; c != to; ++c) {
			if (c->second == it->first) {
				mByCount.erase(c);
				break;
			}
		}
		mFree -= it->second;
		mByFirst.erase(it);
	}

	bool FreeRanges::give(const uint64_t first, const uint64_t count) {
		if (count == 0) {
			return true;
		}
		uint64_t start = first;
		uint64_t end = first + count;
		auto next = mByFirst.lower_bound(first);
		// A range free already, in part or whole, is given back twice: nothing is changed.
		if (next != mByFirst.end() && next->first < end) {
			return false;
		}
		if (next != mByFirst.begin()) {
			const auto before = std::prev(next);
			if (before->first + before->second > start) {
				return false;
			}
			if (before->first + before->second == start) {
				start = before->first;
				erase(before);
			}
		}
		if (const auto after = mByFirst.find(end); after != mByFirst.end()) {
			end = after->first + after->second;
			erase(after);
		}
		insert(start, end - start);
		return true;
	}

	uint64_t FreeRanges::take(const uint64_t count) {
		if (count == 0) {
			return 0;
		}
		const auto best = mByCount.lower_bound(count);
		if (best == mByCount.end()) {
			return kNone;
		}
		const uint64_t first = best->second;
		const uint64_t size = best->first;
		mByCount.erase(best);
		mByFirst.erase(first);
		mFree -= size;
		if (size > count) {
			insert(first + count, size - count);
		}
		return first;
	}

	std::vector<Run> pack(std::vector<uint64_t>& at, const std::vector<uint64_t>& counts, const uint64_t start) {
		std::vector<size_t> order(at.size());
		for (size_t i = 0; i < order.size(); ++i) {
			order[i] = i;
		}
		std::sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return at[a] < at[b]; });
		std::vector<Run> runs;
		uint64_t to = start;
		for (const size_t i : order) {
			const uint64_t count = counts[i];
			if (count > 0) {
				if (!runs.empty() && runs.back().from + runs.back().count == at[i] && runs.back().to + runs.back().count == to) {
					runs.back().count += count;
				}
				else {
					runs.push_back({ at[i], to, count });
				}
			}
			at[i] = to;
			to += count;
		}
		return runs;
	}

	uint64_t FreeRanges::largest() const {
		return mByCount.empty() ? 0 : mByCount.rbegin()->first;
	}

	uint64_t FreeRanges::endingAt(const uint64_t end) const {
		auto it = mByFirst.lower_bound(end);
		if (it == mByFirst.begin()) {
			return 0;
		}
		--it;
		return it->first + it->second == end ? it->second : 0;
	}

	uint32_t levelFor(const Chain& chain, const float pixels, const Screen screen) {
		const uint32_t levels = std::clamp(chain.levels, 1u, kMostLevels);
		if (levels == 1) {
			return 0;
		}
		if (!(pixels > 0.f)) {
			return levels - 1;
		}
		// sfeLodAllowed of a copy whose diameter covers `pixels`: the screen's pixels over them.
		const float across = (std::max)(pixels, 1e-6f);
		return Render::LodRule::sfeLodLevel(chain.errors.data(), chain.lost.data(), levels, screen.lodPixels / across,
			screen.lodLostPixels / across);
	}

	uint32_t wantedLevel(const Chain& chain, const Fit fit, const Screen screen) {
		const uint32_t asked = (std::min)(levelFor(chain, chain.need * fit.unseen, screen), levelFor(chain, chain.seen * fit.seen, screen));
		return (std::min)(asked, chain.pinned);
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

	Plan plan(const std::vector<Chain>& chains, const PlanSettings& settings, const Fit last, const double now) {
		Plan out;
		const auto bytesAt = [&](const size_t i, const uint32_t level) {
			const auto& chain = chains[i];
			return chain.bytes[(std::min)(level, std::clamp(chain.levels, 1u, kMostLevels) - 1)];
		};
		for (size_t i = 0; i < chains.size(); ++i) {
			out.held += bytesAt(i, chains[i].held);
		}
		const auto asked = [&](const float step) {
			const Fit fit = fitAt(step);
			uint64_t bytes = 0;
			for (size_t i = 0; i < chains.size(); ++i) {
				bytes += bytesAt(i, wantedLevel(chains[i], fit, settings.screen));
			}
			return bytes;
		};
		// The largest step whose asks are within `limit`: 2 where every need whole is, 0 where not even the coarsest are
		// (the asks at 0: every chain at its coarsest, the pinned at theirs). Halved toward it, as the asks only grow with
		// the step.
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
		out.over = asked(0.f) > settings.budget;

		std::vector<Change> finer;
		std::vector<Change> coarser;
		for (size_t i = 0; i < chains.size(); ++i) {
			const uint32_t want = wantedLevel(chains[i], fit, settings.screen);
			if (want < chains[i].held) {
				finer.push_back({ i, want });
			}
			else if (want > chains[i].held) {
				coarser.push_back({ i, want });
			}
		}
		// The longest unasked let go of first. The finer: what is drawn now short of what it asks first, then the most
		// levels short of what is asked, then the largest on screen.
		std::stable_sort(coarser.begin(), coarser.end(), [&](const Change& a, const Change& b) {
			return chains[a.chain].wanted < chains[b.chain].wanted;
		});
		const auto seenShort = [&](const Change& change) {
			const auto& chain = chains[change.chain];
			return chain.seen > 0.f && levelFor(chain, chain.seen * fit.seen, settings.screen) < chain.held;
		};
		std::stable_sort(finer.begin(), finer.end(), [&](const Change& a, const Change& b) {
			const bool seenA = seenShort(a);
			const bool seenB = seenShort(b);
			if (seenA != seenB) {
				return seenA;
			}
			const uint32_t shortA = chains[a.chain].held - a.level;
			const uint32_t shortB = chains[b.chain].held - b.level;
			if (shortA != shortB) {
				return shortA > shortB;
			}
			const float pixelsA = (std::max)(chains[a.chain].seen, chains[a.chain].need);
			const float pixelsB = (std::max)(chains[b.chain].seen, chains[b.chain].need);
			return pixelsA > pixelsB;
		});
		uint64_t adding = 0;
		for (const auto& change : finer) {
			adding += bytesAt(change.chain, change.level) - bytesAt(change.chain, chains[change.chain].held);
		}

		// Let go of: what has not been asked for in keepSeconds, and as much more as the finer ones need room for.
		uint64_t after = out.held;
		for (const auto& change : coarser) {
			const auto& chain = chains[change.chain];
			const bool stale = now - chain.wanted >= settings.keepSeconds;
			if (!stale && after + adding <= settings.budget) {
				continue;
			}
			out.changes.push_back(change);
			after -= bytesAt(change.chain, chain.held) - bytesAt(change.chain, change.level);
		}
		// Made finer: each that fits with what is held after the drops; a pinned one as far as its pin whatever.
		for (const auto& change : finer) {
			const auto& chain = chains[change.chain];
			const uint64_t more = bytesAt(change.chain, change.level) - bytesAt(change.chain, chain.held);
			if (after + more <= settings.budget) {
				out.changes.push_back(change);
				after += more;
			}
			else if (chain.pinned < chain.held) {
				out.changes.push_back({ change.chain, chain.pinned });
				after += bytesAt(change.chain, chain.pinned) - bytesAt(change.chain, chain.held);
			}
		}
		return out;
	}
}
