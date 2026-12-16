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
		mByCount.erase({ it->second, it->first });
		mFree -= it->second;
		mByFirst.erase(it);
	}

	bool FreeRanges::give(const uint64_t first, const uint64_t count) {
		if (count == 0) {
			return true;
		}
		const uint64_t end = first + count;
		auto next = mByFirst.lower_bound(first);
		// A range free already, in part or whole, is given back twice: nothing is changed.
		if (next != mByFirst.end() && next->first < end) {
			return false;
		}
		auto before = mByFirst.end();
		if (next != mByFirst.begin()) {
			before = std::prev(next);
			if (before->first + before->second > first) {
				return false;
			}
			if (before->first + before->second != first) {
				before = mByFirst.end();
			}
		}
		const bool joinsNext = next != mByFirst.end() && next->first == end;
		mFree += count;
		// Joined to the free ranges either side by changing them where they are, no node made: thousands are given back in
		// a frame where many levels are let go of at once.
		if (before != mByFirst.end()) {
			auto byCount = mByCount.extract({ before->second, before->first });
			before->second += count;
			if (joinsNext) {
				before->second += next->second;
				mByCount.erase({ next->second, next->first });
				mByFirst.erase(next);
			}
			byCount.value() = { before->second, before->first };
			mByCount.insert(std::move(byCount));
			return true;
		}
		if (joinsNext) {
			auto byFirst = mByFirst.extract(next);
			auto byCount = mByCount.extract({ byFirst.mapped(), byFirst.key() });
			byFirst.key() = first;
			byFirst.mapped() += count;
			byCount.value() = { byFirst.mapped(), first };
			mByFirst.insert(std::move(byFirst));
			mByCount.insert(std::move(byCount));
			return true;
		}
		mByFirst.emplace_hint(next, first, count);
		mByCount.emplace(count, first);
		return true;
	}

	bool FreeRanges::takeAt(const uint64_t first, const uint64_t count) {
		if (count == 0) {
			return true;
		}
		auto it = mByFirst.upper_bound(first);
		if (it == mByFirst.begin()) {
			return false;
		}
		--it;
		const uint64_t start = it->first;
		const uint64_t size = it->second;
		if (start + size < first + count) {
			return false;
		}
		erase(it);
		if (first > start) {
			insert(start, first - start);
		}
		if (start + size > first + count) {
			insert(first + count, start + size - (first + count));
		}
		return true;
	}

	uint64_t FreeRanges::takeFirst(const uint64_t count) {
		if (count == 0) {
			return 0;
		}
		for (const auto& [first, size] : mByFirst) {
			if (size >= count) {
				const uint64_t at = first;
				takeAt(at, count);
				return at;
			}
		}
		return kNone;
	}

	uint64_t FreeRanges::take(const uint64_t count) {
		if (count == 0) {
			return 0;
		}
		const auto best = mByCount.lower_bound({ count, 0 });
		if (best == mByCount.end()) {
			return kNone;
		}
		const uint64_t first = best->second;
		const uint64_t size = best->first;
		mFree -= count;
		if (size == count) {
			mByCount.erase(best);
			mByFirst.erase(first);
			return first;
		}
		// The rest of it, its nodes kept.
		auto byCount = mByCount.extract(best);
		auto byFirst = mByFirst.extract(first);
		byFirst.key() = first + count;
		byFirst.mapped() = size - count;
		byCount.value() = { size - count, first + count };
		mByFirst.insert(std::move(byFirst));
		mByCount.insert(std::move(byCount));
		return first;
	}

	namespace {
		constexpr size_t kFree = SIZE_MAX;
		// The most stretches a clearing tries to place the pieces of, the fewest units first: past them the buffer is made
		// larger.
		constexpr size_t kClearingTries = 16;

		// A free range or a piece, as they lie.
		struct Segment {
			uint64_t first = 0;
			uint64_t count = 0;
			size_t piece = kFree;
		};

		std::vector<Segment> segmentsOf(const FreeRanges& free, const std::vector<Piece>& pieces) {
			std::vector<Segment> segments;
			segments.reserve(free.pieces() + pieces.size());
			for (const auto& [first, count] : free.ranges()) {
				segments.push_back({ first, count, kFree });
			}
			for (size_t i = 0; i < pieces.size(); ++i) {
				if (pieces[i].count > 0) {
					segments.push_back({ pieces[i].first, pieces[i].count, i });
				}
			}
			std::sort(segments.begin(), segments.end(), [](const Segment& a, const Segment& b) { return a.first < b.first; });
			return segments;
		}

		// The pieces of segments [from, to) placed in the free ranges outside them, each the best fit in turn, the largest
		// first: false where one finds none. Tried for many stretches, the free ranges are not copied for each: what a piece
		// placed takes of a range is kept apart, the range's start moved past it (a few pieces, a few ranges).
		bool placeOut(const FreeRanges& free, const std::vector<Segment>& segments, const size_t from, const size_t to, Clearing& out) {
			const uint64_t stretchFirst = segments[from].first;
			const uint64_t stretchEnd = segments[to - 1].first + segments[to - 1].count;
			// The ranges a placed piece took the start of: where each began, where it begins now, its length now.
			struct Taken {
				uint64_t was = 0;
				uint64_t first = 0;
				uint64_t count = 0;
			};
			std::vector<Taken> taken;
			const auto take = [&](const uint64_t count) {
				// The shortest of the ranges outside the stretch as they were, not taken from, that is long enough...
				uint64_t bestFirst = FreeRanges::kNone;
				uint64_t bestCount = UINT64_MAX;
				for (auto it = free.byCount().lower_bound({ count, 0 }); it != free.byCount().end(); ++it) {
					const uint64_t first = it->second;
					if (first >= stretchFirst && first < stretchEnd) {
						continue;
					}
					if (std::any_of(taken.begin(), taken.end(), [&](const Taken& one) { return one.was == first; })) {
						continue;
					}
					bestFirst = first;
					bestCount = it->first;
					break;
				}
				// ...or of those taken from, what is left of them.
				Taken* from = nullptr;
				for (auto& one : taken) {
					if (one.count >= count && one.count < bestCount) {
						from = &one;
						bestCount = one.count;
					}
				}
				if (from) {
					const uint64_t at = from->first;
					from->first += count;
					from->count -= count;
					return at;
				}
				if (bestFirst != FreeRanges::kNone) {
					taken.push_back({ bestFirst, bestFirst + count, bestCount - count });
				}
				return bestFirst;
			};
			std::vector<size_t> moved;
			for (size_t s = from; s < to; ++s) {
				if (segments[s].piece != kFree) {
					moved.push_back(s);
				}
			}
			std::stable_sort(moved.begin(), moved.end(), [&](const size_t a, const size_t b) { return segments[a].count > segments[b].count; });
			out.moved.clear();
			out.to.clear();
			out.units = 0;
			for (const size_t s : moved) {
				const uint64_t at = take(segments[s].count);
				if (at == FreeRanges::kNone) {
					return false;
				}
				out.moved.push_back(segments[s].piece);
				out.to.push_back(at);
				out.units += segments[s].count;
			}
			return true;
		}
	}

	Clearing clearing(const FreeRanges& free, const std::vector<Piece>& pieces, const uint64_t count) {
		Clearing out;
		if (count == 0) {
			return out;
		}
		const auto segments = segmentsOf(free, pieces);
		// Every run of whole segments at least `count` long within a stretch of them lying back to back, the shortest from
		// each segment on: what its pieces hold.
		struct Candidate {
			uint64_t units = 0;
			size_t from = 0;
			size_t to = 0;
		};
		std::vector<Candidate> candidates;
		for (size_t start = 0; start < segments.size();) {
			size_t end = start + 1;
			while (end < segments.size() && segments[end].first == segments[end - 1].first + segments[end - 1].count) {
				++end;
			}
			uint64_t length = 0;
			uint64_t units = 0;
			size_t next = start;
			for (size_t first = start; first < end; ++first) {
				while (next < end && length < count) {
					length += segments[next].count;
					units += segments[next].piece != kFree ? segments[next].count : 0;
					++next;
				}
				if (length < count) {
					break;
				}
				candidates.push_back({ units, first, next });
				length -= segments[first].count;
				units -= segments[first].piece != kFree ? segments[first].count : 0;
			}
			start = end;
		}
		std::stable_sort(candidates.begin(), candidates.end(), [](const Candidate& a, const Candidate& b) { return a.units < b.units; });
		for (size_t tried = 0; tried < candidates.size() && tried < kClearingTries; ++tried) {
			const auto& candidate = candidates[tried];
			// Its pieces go where the stretch is not.
			if (placeOut(free, segments, candidate.from, candidate.to, out)) {
				out.first = segments[candidate.from].first;
				const auto& last = segments[candidate.to - 1];
				out.count = last.first + last.count - out.first;
				return out;
			}
		}
		out = {};
		return out;
	}

	Laid layAgain(const std::vector<Piece>& fixed, const std::vector<uint64_t>& sizes, const uint64_t want, const uint64_t ask) {
		Laid out;
		// Laid in a room long enough for any order: the fixed ones' reach, and every piece after it.
		uint64_t reach = want;
		uint64_t total = 0;
		for (const auto& range : fixed) {
			reach = (std::max)(reach, range.first + range.count);
		}
		for (const uint64_t size : sizes) {
			total += size;
		}
		const uint64_t room = reach + total + ask;
		FreeRanges free;
		if (room > 0) {
			free.give(0, room);
		}
		for (const auto& range : fixed) {
			free.takeAt(range.first, range.count);
		}
		// The largest first, each in the free range nearest the start it fits: the small ones fill what is left between.
		std::vector<size_t> order(sizes.size());
		for (size_t i = 0; i < order.size(); ++i) {
			order[i] = i;
		}
		std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return sizes[a] > sizes[b]; });
		out.at.assign(sizes.size(), 0);
		uint64_t end = 0;
		for (const auto& range : fixed) {
			end = (std::max)(end, range.first + range.count);
		}
		for (const size_t i : order) {
			if (sizes[i] == 0) {
				continue;
			}
			out.at[i] = free.takeFirst(sizes[i]);
			end = (std::max)(end, out.at[i] + sizes[i]);
		}
		out.room = (std::max)(want, end + ask);
		if (out.room < room) {
			free.takeAt(out.room, room - out.room);
		}
		out.free = std::move(free);
		return out;
	}

	float pressureAfter(const float pressure, const Plan& made, const PlanSettings& settings, const float most) {
		constexpr float kUp = 1.25f;
		constexpr float kDown = 1.1f;
		const float top = (std::max)(1.f, most);
		const float now = std::clamp(pressure, 1.f, top);
		if (made.over) {
			return (std::min)(now * kUp, top);
		}
		if (static_cast<double>(made.least) <= static_cast<double>(settings.budget) * settings.lowerAt) {
			return (std::max)(1.f, now / kDown);
		}
		return now;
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
		if (pixels >= kWholePixels) {
			return 0;
		}
		// sfeLodAllowed of a copy whose diameter covers `pixels`: the screen's pixels over them.
		const float across = (std::max)(pixels, 1e-6f);
		return Render::LodRule::sfeLodLevel(chain.errors.data(), chain.lost.data(), levels, screen.lodPixels / across,
			screen.lodLostPixels / across);
	}

	namespace {
		// `pixels` a copy asks for with `share` of them held (Fit): a whole ask stays whole while any of it is held.
		float heldPixels(const float pixels, const float share) {
			return pixels >= kWholePixels && share > 0.f ? pixels : pixels * share;
		}
	}

	uint32_t wantedLevel(const Chain& chain, const Fit fit, const Screen screen) {
		if (!chain.askedNow()) {
			return std::clamp(chain.levels, 1u, kMostLevels);
		}
		const uint32_t asked = (std::min)(levelFor(chain, heldPixels(chain.need, fit.unseen), screen),
			levelFor(chain, heldPixels(chain.seen, fit.seen), screen));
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
		const size_t count = chains.size();
		const auto levelsOf = [&](const size_t i) { return std::clamp(chains[i].levels, 1u, kMostLevels); };
		// What a chain takes held from `level` on: its coarsest and the finer ones; nothing past its levels.
		const auto bytesAt = [&](const size_t i, const uint32_t level) -> uint64_t {
			const uint32_t levels = levelsOf(i);
			return level >= levels ? 0 : chains[i].root + chains[i].bytes[level];
		};
		std::vector<uint32_t> held(count);
		for (size_t i = 0; i < count; ++i) {
			held[i] = (std::min)(chains[i].held, levelsOf(i));
			out.held += bytesAt(i, held[i]);
		}
		const auto asked = [&](const float step) {
			const Fit fit = fitAt(step);
			uint64_t bytes = 0;
			for (size_t i = 0; i < count; ++i) {
				bytes += bytesAt(i, wantedLevel(chains[i], fit, settings.screen));
			}
			return bytes;
		};
		// The largest step whose asks are within `limit`: 2 where every need whole is, 0 where not even the coarsest are
		// (the asks at 0: every chain asked for at its coarsest, the pinned at theirs). Halved toward it, as the asks only
		// grow with the step.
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
		const auto well = static_cast<uint64_t>(static_cast<double>(settings.budget) * settings.lowerAt);
		const float lastStep = stepOf(last);
		float step = stepWithin(settings.budget);
		if (step > lastStep) {
			step = (std::max)(lastStep, stepWithin(well));
		}
		const Fit fit = fitAt(step);
		out.fit = fit;
		out.asked = asked(step);
		out.least = asked(0.f);
		out.over = out.least > settings.budget;

		std::vector<uint32_t> want(count);
		std::vector<Change> finer;
		std::vector<Change> coarser;
		for (size_t i = 0; i < count; ++i) {
			want[i] = wantedLevel(chains[i], fit, settings.screen);
			if (want[i] < held[i]) {
				finer.push_back({ i, want[i] });
			}
			else if (want[i] > held[i]) {
				coarser.push_back({ i, want[i] });
			}
		}
		// The longest unasked let go of first. The finer: a chain holding none first, then what is drawn now short of what
		// it asks, then the most levels short of what is asked, then the largest on screen.
		std::stable_sort(coarser.begin(), coarser.end(), [&](const Change& a, const Change& b) {
			return chains[a.chain].wanted < chains[b.chain].wanted;
		});
		const auto seenShort = [&](const Change& change) {
			const auto& chain = chains[change.chain];
			return chain.seen > 0.f && levelFor(chain, heldPixels(chain.seen, fit.seen), settings.screen) < held[change.chain];
		};
		std::stable_sort(finer.begin(), finer.end(), [&](const Change& a, const Change& b) {
			const bool bareA = held[a.chain] >= levelsOf(a.chain);
			const bool bareB = held[b.chain] >= levelsOf(b.chain);
			if (bareA != bareB) {
				return bareA;
			}
			const bool seenA = seenShort(a);
			const bool seenB = seenShort(b);
			if (seenA != seenB) {
				return seenA;
			}
			const uint32_t shortA = held[a.chain] - a.level;
			const uint32_t shortB = held[b.chain] - b.level;
			if (shortA != shortB) {
				return shortA > shortB;
			}
			const float pixelsA = (std::max)(chains[a.chain].seen, chains[a.chain].need);
			const float pixelsB = (std::max)(chains[b.chain].seen, chains[b.chain].need);
			return pixelsA > pixelsB;
		});
		uint64_t adding = 0;
		for (const auto& change : finer) {
			adding += bytesAt(change.chain, change.level) - bytesAt(change.chain, held[change.chain]);
		}

		// What each is to hold, and the order the changes are made in.
		std::vector<uint32_t> to = held;
		std::vector<size_t> order;
		uint64_t after = out.held;
		// The finer levels no longer asked for: those not asked for in keepSeconds, and as many more as the finer ones need
		// room for.
		for (const auto& change : coarser) {
			const size_t i = change.chain;
			const uint32_t level = (std::min)(change.level, levelsOf(i) - 1);
			if (level <= to[i]) {
				continue;
			}
			const bool stale = now - chains[i].wanted >= settings.keepSeconds;
			if (!stale && after + adding <= settings.budget) {
				continue;
			}
			after -= bytesAt(i, to[i]) - bytesAt(i, level);
			to[i] = level;
			order.push_back(i);
		}
		// Then the coarsest levels of the chains none asks for, as long as room is needed still. Every finer level not asked
		// for is let go of by then: room was needed for each.
		for (const auto& change : coarser) {
			if (after + adding <= settings.budget) {
				break;
			}
			const size_t i = change.chain;
			if (change.level < levelsOf(i) || to[i] >= levelsOf(i)) {
				continue;
			}
			after -= bytesAt(i, to[i]);
			if (to[i] == held[i]) {
				order.push_back(i);
			}
			to[i] = levelsOf(i);
		}
		// Made finer: each that fits with what is held after the drops; a pinned one as far as its pin, and a chain asked for
		// holding none its coarsest, whatever.
		bool allHeld = true;
		for (const auto& change : finer) {
			const size_t i = change.chain;
			const auto& chain = chains[i];
			const uint64_t more = bytesAt(i, change.level) - bytesAt(i, to[i]);
			if (after + more <= settings.budget) {
				to[i] = change.level;
				after += more;
			}
			else {
				allHeld = false;
				const uint32_t least = chain.pinned < to[i] ? chain.pinned : to[i] >= levelsOf(i) ? levelsOf(i) - 1 : to[i];
				if (least == to[i]) {
					continue;
				}
				after += bytesAt(i, least) - bytesAt(i, to[i]);
				to[i] = least;
			}
			order.push_back(i);
		}
		// The coarsest levels of the chains none asks for taken back, those asked for last first, once all that is asked for
		// is held and each fits well inside the budget -- as are those just let go of that fit so after all.
		if (allHeld) {
			std::vector<size_t> back;
			for (size_t i = 0; i < count; ++i) {
				if (to[i] >= levelsOf(i) && !chains[i].askedNow()) {
					back.push_back(i);
				}
			}
			std::stable_sort(back.begin(), back.end(), [&](const size_t a, const size_t b) { return chains[a].asked > chains[b].asked; });
			for (const size_t i : back) {
				const uint64_t root = bytesAt(i, levelsOf(i) - 1);
				if (after + root > well) {
					continue;
				}
				after += root;
				if (held[i] >= levelsOf(i)) {
					order.push_back(i);
				}
				to[i] = levelsOf(i) - 1;
			}
		}
		std::vector<bool> told(count, false);
		for (const size_t i : order) {
			if (!told[i] && to[i] != held[i]) {
				out.changes.push_back({ i, to[i] });
			}
			told[i] = true;
		}
		for (size_t i = 0; i < count; ++i) {
			if (to[i] < levelsOf(i)) {
				out.roots += chains[i].root;
			}
			else {
				++out.bare;
			}
		}
		return out;
	}
}
