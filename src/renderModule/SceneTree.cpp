#include "SceneTree.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <numeric>
#include <tuple>

#include "SceneCullRule.h"
#include "assetsModule/modelModule/BoundingVolume.h"
#include "multithreading/Tasks.h"

namespace SFE::Render {
	using namespace SceneCullRule;

	namespace {
		// The farthest a coordinate is taken as: past it a box reaches everywhere, still finite.
		constexpr float kFar = 1.0e30f;
		// How much larger a cell's box and reach square are than what they hold: what the tests' rounding can part a box
		// held inside another from it by is far less, so a cell is never passed over while a copy in it is taken.
		constexpr float kPadRelative = 1.f / 1048576.f;
		constexpr float kPadAbsolute = 1.0e-6f;
		// Side by side when there is this much to do: cells measured again (each of its children, and each of its copies when
		// its own measure went stale), copies told of. Below it the threads' waking costs more than they save.
		constexpr size_t kParallelMeasures = 32768;
		constexpr size_t kParallelCopies = 4096;

		float padDown(const float v) {
			return v - (std::fabs(v) * kPadRelative + kPadAbsolute);
		}
		float padUp(const float v) {
			return v + (std::fabs(v) * kPadRelative + kPadAbsolute);
		}
		float clampedLow(const float v) {
			return v >= -kFar ? (std::min)(v, kFar) : -kFar; // not a number: as low as can be
		}
		float clampedHigh(const float v) {
			return v <= kFar ? (std::max)(v, -kFar) : kFar;
		}
		float radiusOf(const vec3& lo, const vec3& hi) {
			return sfeSceneRadius(sfeSceneHalf(lo[0], hi[0]), sfeSceneHalf(lo[1], hi[1]), sfeSceneHalf(lo[2], hi[2]));
		}
		// Ranges sorted and joined where they touch or lie within a few slots of each other.
		std::vector<std::pair<uint32_t, uint32_t>> joined(std::vector<std::pair<uint32_t, uint32_t>> ranges) {
			std::sort(ranges.begin(), ranges.end());
			std::vector<std::pair<uint32_t, uint32_t>> out;
			for (const auto& range : ranges) {
				if (!out.empty() && range.first <= out.back().second + 8) {
					out.back().second = (std::max)(out.back().second, range.second);
				}
				else {
					out.push_back(range);
				}
			}
			return out;
		}
		SfeTreeNode freedRecord() {
			SfeTreeNode record{};
			std::fill(std::begin(record.children), std::end(record.children), kSfeTreeNone);
			return record;
		}
	}

	size_t SceneTree::KeyHash::operator()(const Key& key) const {
		uint64_t h = 0x9E3779B97F4A7C15ull * (static_cast<uint64_t>(static_cast<uint32_t>(key.x)) + 1);
		h ^= (h >> 29) ^ (0xBF58476D1CE4E5B9ull * (static_cast<uint64_t>(static_cast<uint32_t>(key.y)) + 0x632BE59BD9B4E019ull));
		h ^= (h >> 31) ^ (0x94D049BB133111EBull * (static_cast<uint64_t>(static_cast<uint32_t>(key.z)) + 0x2545F4914F6CDD1Dull));
		h ^= (h >> 27) ^ (static_cast<uint64_t>(key.level) * 0xD6E8FEB86659FD93ull);
		return static_cast<size_t>(h ^ (h >> 32));
	}

	SceneTree::View SceneTree::View::of(const FrustumModule::Frustum& frustum) {
		View view;
		view.shapeCount = 6;
		const FrustumModule::Plane* planes[6] = { &frustum.leftFace, &frustum.rightFace, &frustum.topFace, &frustum.bottomFace,
			&frustum.nearFace, &frustum.farFace };
		for (size_t i = 0; i < 6; ++i) {
			view.shapes[i] = Math::Vec4{ planes[i]->normal.x, planes[i]->normal.y, planes[i]->normal.z, planes[i]->distance };
		}
		return view;
	}

	SceneTree::SceneTree(const SceneTreeOptions& options) : mOptions(options) {
		mOptions.levels = std::clamp(mOptions.levels, 1u, 24u);
		if (!(mOptions.cell > 0.f) || !std::isfinite(mOptions.cell)) {
			mOptions.cell = 32.f;
		}
		mQueued.resize(mOptions.levels);
	}

	SceneTree::Item SceneTree::sane(const Item& item) {
		Item out = item;
		for (int axis = 0; axis < 3; ++axis) {
			float lo = clampedLow(item.lo[axis]);
			float hi = clampedHigh(item.hi[axis]);
			if (lo > hi) {
				std::swap(lo, hi);
			}
			out.lo[axis] = lo;
			out.hi[axis] = hi;
		}
		out.origin = Math::Vec2{ std::clamp(std::isnan(item.origin.x) ? 0.f : item.origin.x, -kFar, kFar),
			std::clamp(std::isnan(item.origin.y) ? 0.f : item.origin.y, -kFar, kFar) };
		out.reach = item.reach > 0.f ? (std::min)(item.reach, kFar) : 0.f; // not a number: any distance
		return out;
	}

	bool SceneTree::boxSeen(const View& view, const vec3& lo, const vec3& hi) {
		const float cx = sfeSceneMid(lo[0], hi[0]);
		const float cy = sfeSceneMid(lo[1], hi[1]);
		const float cz = sfeSceneMid(lo[2], hi[2]);
		const float ex = sfeSceneHalf(lo[0], hi[0]);
		const float ey = sfeSceneHalf(lo[1], hi[1]);
		const float ez = sfeSceneHalf(lo[2], hi[2]);
		const uint32_t count = (std::min)(view.shapeCount, static_cast<uint32_t>(view.shapes.size()));
		if (!view.spheres) {
			for (uint32_t i = 0; i < count; ++i) {
				const auto& s = view.shapes[i];
				if (sfeSceneOutsidePlane(cx, cy, cz, ex, ey, ez, s.x, s.y, s.z, s.w)) {
					return false;
				}
			}
			return true;
		}
		for (uint32_t i = 0; i < count; ++i) {
			const auto& s = view.shapes[i];
			if (sfeSceneTouchesSphere(cx, cy, cz, ex, ey, ez, s.x, s.y, s.z, s.w)) {
				return true;
			}
		}
		return false;
	}

	bool SceneTree::seenAcross(const View& view, const float radius, const vec3& lo, const vec3& hi) {
		const float nearest = sfeSceneBoxDistance(sfeSceneMid(lo[0], hi[0]), sfeSceneMid(lo[1], hi[1]), sfeSceneMid(lo[2], hi[2]), sfeSceneHalf(lo[0], hi[0]),
			sfeSceneHalf(lo[1], hi[1]), sfeSceneHalf(lo[2], hi[2]), view.eye.x, view.eye.y, view.eye.z);
		return sfeSceneSeenAcross(radius, nearest, view.pixelsPerUnit, view.leastPixels);
	}

	bool SceneTree::itemTaken(const View& view, const SfeTreeItem& record, const Reach& reach) {
		const float radius = radiusOf(record.lo, record.hi);
		return sfeSceneWanted(record.mask, view.mask) && sfeSceneInReach(reach.x, reach.z, reach.reach, view.from.x, view.from.y)
			&& sfeSceneLargeEnough(radius, view.texelsPerMetre, view.minTexels) && seenAcross(view, radius, record.lo, record.hi)
			&& boxSeen(view, record.lo, record.hi);
	}

	bool SceneTree::cellTaken(const View& view, const SfeTreeNode& record) {
		return sfeSceneWanted(record.mask, view.mask) && sfeSceneCellInReach(record.reach[0], record.reach[1], record.reach[2], record.reach[3], view.from.x, view.from.y)
			&& sfeSceneLargeEnough(record.largest, view.texelsPerMetre, view.minTexels) && seenAcross(view, record.largest, record.lo, record.hi)
			&& boxSeen(view, record.lo, record.hi);
	}

	bool SceneTree::takes(const View& view, const Item& item) {
		const Item s = sane(item);
		SfeTreeItem record{};
		for (int axis = 0; axis < 3; ++axis) {
			record.lo[axis] = s.lo[axis];
			record.hi[axis] = s.hi[axis];
		}
		record.mask = s.mask;
		return itemTaken(view, record, Reach{ s.origin.x, s.origin.y, s.reach });
	}

	SceneTree::Item SceneTree::itemOf(const uint32_t object) const {
		Item item;
		if (contains(object)) {
			const auto& record = mItems[mWhere[object].slot];
			const auto reach = reachOf(object);
			for (int axis = 0; axis < 3; ++axis) {
				item.lo[axis] = record.lo[axis];
				item.hi[axis] = record.hi[axis];
			}
			item.origin = { reach.x, reach.z };
			item.reach = reach.reach;
			item.mask = record.mask;
		}
		return item;
	}

	uint32_t SceneTree::levelOf(const float edge) const {
		uint32_t level = 0;
		float size = mOptions.cell;
		while (size < edge && level + 1 < mOptions.levels) {
			size *= 2.f;
			++level;
		}
		return level;
	}

	float SceneTree::edgeOf(const uint32_t level) const {
		return std::ldexp(mOptions.cell, static_cast<int>(level));
	}

	SceneTree::Key SceneTree::keyOf(const SfeTreeItem& record) const {
		const float edge = (std::max)({ record.hi[0] - record.lo[0], record.hi[1] - record.lo[1], record.hi[2] - record.lo[2] });
		Key key;
		key.level = levelOf(edge);
		const double size = edgeOf(key.level);
		int32_t at[3];
		for (int axis = 0; axis < 3; ++axis) {
			const double cell = std::floor(static_cast<double>(sfeSceneMid(record.lo[axis], record.hi[axis])) / size);
			at[axis] = static_cast<int32_t>(std::clamp(cell, static_cast<double>(std::numeric_limits<int32_t>::min()),
				static_cast<double>(std::numeric_limits<int32_t>::max())));
		}
		key.x = at[0];
		key.y = at[1];
		key.z = at[2];
		return key;
	}

	uint32_t SceneTree::slotOf(const Key& key) {
		return static_cast<uint32_t>((key.x & 1) | ((key.y & 1) << 1) | ((key.z & 1) << 2));
	}

	uint32_t SceneTree::nodeAt(const Key& key) {
		if (const auto it = mByKey.find(key); it != mByKey.end()) {
			return it->second;
		}
		uint32_t node;
		if (!mFreeNodes.empty()) {
			node = mFreeNodes.back();
			mFreeNodes.pop_back();
		}
		else {
			node = static_cast<uint32_t>(mNodes.size());
			mNodes.emplace_back();
			mInfo.emplace_back();
		}
		mByKey.emplace(key, node);
		mNodes[node] = freedRecord();
		mNodes[node].level = key.level;
		// Nothing under it yet: a box past everything, so the first measure of it is a change its parent hears of.
		for (int axis = 0; axis < 3; ++axis) {
			mNodes[node].lo[axis] = kSfeSceneAnywhere;
			mNodes[node].hi[axis] = -kSfeSceneAnywhere;
		}
		mInfo[node] = Node{ key, kNone, 0, false, emptyOwn() };
		if (key.level + 1 < mOptions.levels) {
			// Floor halves of the cell's place, negative ones too (arithmetic shifts).
			const uint32_t parent = nodeAt(Key{ key.x >> 1, key.y >> 1, key.z >> 1, key.level + 1 });
			mInfo[node].parent = parent;
			mNodes[node].parent = parent;
			mNodes[parent].children[slotOf(key)] = node;
			dirtyNode(parent);
		}
		else {
			mRoots.push_back(node);
			mRootsDirty = true;
		}
		dirtyNode(node);
		return node;
	}

	void SceneTree::removeNode(const uint32_t node) {
		const Node info = mInfo[node];
		if (info.capacity > 0) {
			release(mNodes[node].firstItem, info.capacity);
		}
		mByKey.erase(info.key);
		if (info.parent != kNone) {
			mNodes[info.parent].children[slotOf(info.key)] = kNone;
			dirtyNode(info.parent);
			queue(info.parent);
		}
		else {
			mRoots.erase(std::find(mRoots.begin(), mRoots.end(), node));
			mRootsDirty = true;
		}
		mNodes[node] = freedRecord();
		mInfo[node] = Node{};
		mFreeNodes.push_back(node);
		dirtyNode(node);
	}

	void SceneTree::queue(const uint32_t node) {
		if (!mInfo[node].queued) {
			mInfo[node].queued = true;
			mQueued[mInfo[node].key.level].push_back(node);
		}
	}

	void SceneTree::keepReach(const uint32_t object, const Reach& reach) {
		if (reach.reach > 0.f) {
			mReach[object] = reach;
		}
		else if (!mReach.empty()) {
			mReach.erase(object);
		}
	}

	void SceneTree::roomFor(const size_t slots) {
		if (slots > mItems.capacity()) {
			mItems.reserve(slots + slots / 8);
		}
	}

	uint32_t SceneTree::allocate(const uint32_t capacity) {
		const auto runClass = static_cast<size_t>(std::countr_zero(capacity / kLeastSlots));
		if (runClass < mFreeRuns.size() && !mFreeRuns[runClass].empty()) {
			const uint32_t first = mFreeRuns[runClass].back();
			mFreeRuns[runClass].pop_back();
			return first;
		}
		const auto first = static_cast<uint32_t>(mItems.size());
		roomFor(mItems.size() + capacity);
		mItems.resize(mItems.size() + capacity);
		dirtyItems(first, first + capacity);
		return first;
	}

	void SceneTree::release(const uint32_t first, const uint32_t capacity) {
		const auto runClass = static_cast<size_t>(std::countr_zero(capacity / kLeastSlots));
		if (mFreeRuns.size() <= runClass) {
			mFreeRuns.resize(runClass + 1);
		}
		mFreeRuns[runClass].push_back(first);
	}

	void SceneTree::moveRun(const uint32_t node, const uint32_t capacity) {
		SfeTreeNode& record = mNodes[node];
		Node& info = mInfo[node];
		const uint32_t oldFirst = record.firstItem;
		const uint32_t oldCapacity = info.capacity;
		const uint32_t count = record.itemCount;
		uint32_t first = 0;
		if (capacity > 0) {
			first = allocate(capacity);
			for (uint32_t i = 0; i < count; ++i) {
				mItems[first + i] = mItems[oldFirst + i];
				mWhere[mItems[first + i].object].slot = first + i;
			}
			dirtyItems(first, first + count);
		}
		if (oldCapacity > 0) {
			for (uint32_t i = 0; i < count; ++i) {
				mItems[oldFirst + i] = SfeTreeItem{};
			}
			dirtyItems(oldFirst, oldFirst + count);
			release(oldFirst, oldCapacity);
		}
		mNodes[node].firstItem = first;
		mInfo[node].capacity = capacity;
		dirtyNode(node);
	}

	void SceneTree::removeAt(const uint32_t object) {
		const Where where = mWhere[object];
		SfeTreeNode& record = mNodes[where.node];
		ownDrop(mInfo[where.node].own, mItems[where.slot], reachOf(object));
		keepReach(object, {});
		const uint32_t last = record.firstItem + record.itemCount - 1;
		if (where.slot != last) {
			mItems[where.slot] = mItems[last];
			mWhere[mItems[where.slot].object].slot = where.slot;
			dirtyItems(where.slot, where.slot + 1);
		}
		mItems[last] = SfeTreeItem{};
		dirtyItems(last, last + 1);
		--record.itemCount;
		dirtyNode(where.node);
		queue(where.node);
		mWhere[object] = Where{};
	}

	void SceneTree::set(const std::span<const uint32_t> objects, const std::span<const Item> items) {
		const size_t count = (std::min)(objects.size(), items.size());
		if (count == 0) {
			return;
		}
		std::vector<SfeTreeItem> records(count);
		std::vector<Reach> reaches(count);
		std::vector<Key> keys(count);
		const auto prepare = [&](const size_t i) {
			const Item s = sane(items[i]);
			for (int axis = 0; axis < 3; ++axis) {
				records[i].lo[axis] = s.lo[axis];
				records[i].hi[axis] = s.hi[axis];
			}
			records[i].object = objects[i];
			records[i].mask = s.mask;
			reaches[i] = s.reach > 0.f ? Reach{ s.origin.x, s.origin.y, s.reach } : Reach{};
			keys[i] = keyOf(records[i]);
		};
		if (count >= kParallelCopies) {
			Tasks::forEach(count, prepare, 1024, "Scene tree: copies told of");
		}
		else {
			for (size_t i = 0; i < count; ++i) {
				prepare(i);
			}
		}

		uint32_t most = 0;
		for (size_t i = 0; i < count; ++i) {
			if (objects[i] != kNone) {
				most = (std::max)(most, objects[i]);
			}
		}
		if (mWhere.size() <= most) {
			mWhere.resize(static_cast<size_t>(most) + 1);
			mStamp.resize(mWhere.size(), 0);
		}
		if (++mBatch == 0) {
			std::fill(mStamp.begin(), mStamp.end(), 0);
			mBatch = 1;
		}
		// The last word on each object: walked from the end, the first met of each kept.
		std::vector<uint32_t> kept;
		kept.reserve(count);
		for (size_t i = count; i-- > 0;) {
			const uint32_t object = objects[i];
			if (object == kNone || mStamp[object] == mBatch) {
				continue;
			}
			mStamp[object] = mBatch;
			kept.push_back(static_cast<uint32_t>(i));
		}
		std::reverse(kept.begin(), kept.end());

		// Those staying in their cell change their slot alone, all of them before any copy leaves a cell (moving another
		// into its slot); the rest leave theirs and are laid in by cell below.
		std::vector<uint32_t> staying;
		std::vector<uint32_t> entering;
		for (const uint32_t i : kept) {
			const Where where = mWhere[objects[i]];
			(where.node != kNone && mInfo[where.node].key == keys[i] ? staying : entering).push_back(i);
		}
		const auto change = [&](const uint32_t i) {
			const Where where = mWhere[objects[i]];
			Own& own = mInfo[where.node].own;
			ownDrop(own, mItems[where.slot], reachOf(objects[i]));
			ownTake(own, records[i], reaches[i]);
			mItems[where.slot] = records[i];
		};
		if (staying.size() >= kParallelCopies) {
			// A cell at a time, side by side: a cell's copies one after another into its own measure.
			std::vector<uint32_t> start(mNodes.size() + 1, 0);
			for (const uint32_t i : staying) {
				++start[mWhere[objects[i]].node + 1];
			}
			std::partial_sum(start.begin(), start.end(), start.begin());
			std::vector<uint32_t> at(start.begin(), start.end() - 1);
			std::vector<uint32_t> byCell(staying.size());
			for (const uint32_t i : staying) {
				byCell[at[mWhere[objects[i]].node]++] = i;
			}
			std::vector<uint32_t> cells;
			for (uint32_t node = 0; node < mNodes.size(); ++node) {
				if (start[node + 1] > start[node]) {
					cells.push_back(node);
				}
			}
			Tasks::forEach(cells.size(), [&](const size_t c) {
				for (uint32_t k = start[cells[c]]; k < start[cells[c] + 1]; ++k) {
					change(byCell[k]);
				}
			}, 0, "Scene tree: copies changed in their cells");
		}
		else {
			for (const uint32_t i : staying) {
				change(i);
			}
		}
		for (const uint32_t i : staying) {
			const Where where = mWhere[objects[i]];
			// After the cells changed side by side: the reaches are one table for all of them.
			keepReach(objects[i], reaches[i]);
			dirtyItems(where.slot, where.slot + 1);
			queue(where.node);
		}
		for (const uint32_t i : entering) {
			if (mWhere[objects[i]].node != kNone) {
				removeAt(objects[i]);
			}
			else {
				++mSize;
			}
		}
		const auto before = [&](const uint32_t a, const uint32_t b) {
			const Key& ka = keys[a];
			const Key& kb = keys[b];
			return std::tie(ka.level, ka.x, ka.y, ka.z) < std::tie(kb.level, kb.x, kb.y, kb.z);
		};
		std::stable_sort(entering.begin(), entering.end(), before);
		const auto endOf = [&](const size_t run) {
			size_t end = run + 1;
			while (end < entering.size() && keys[entering[end]] == keys[entering[run]]) {
				++end;
			}
			return end;
		};
		// The room all the runs that grow take, made once: the slots are not copied into a larger table run by run.
		size_t slots = mItems.size();
		for (size_t run = 0; run < entering.size(); run = endOf(run)) {
			const auto cell = mByKey.find(keys[entering[run]]);
			const uint32_t needed = static_cast<uint32_t>(endOf(run) - run) + (cell == mByKey.end() ? 0u : mNodes[cell->second].itemCount);
			if (cell == mByKey.end() || needed > mInfo[cell->second].capacity) {
				slots += (std::max)(kLeastSlots, std::bit_ceil(needed));
			}
		}
		roomFor(slots);
		for (size_t run = 0; run < entering.size();) {
			const size_t end = endOf(run);
			const uint32_t node = nodeAt(keys[entering[run]]);
			const uint32_t needed = mNodes[node].itemCount + static_cast<uint32_t>(end - run);
			if (needed > mInfo[node].capacity) {
				moveRun(node, (std::max)(kLeastSlots, std::bit_ceil(needed)));
			}
			SfeTreeNode& record = mNodes[node];
			const uint32_t first = record.firstItem + record.itemCount;
			for (size_t k = run; k < end; ++k) {
				const uint32_t i = entering[k];
				const uint32_t slot = first + static_cast<uint32_t>(k - run);
				ownTake(mInfo[node].own, records[i], reaches[i]);
				mItems[slot] = records[i];
				keepReach(objects[i], reaches[i]);
				mWhere[objects[i]] = Where{ node, slot };
			}
			record.itemCount = needed;
			dirtyItems(first, first + static_cast<uint32_t>(end - run));
			dirtyNode(node);
			queue(node);
			run = end;
		}
		refit();
	}

	void SceneTree::remove(const std::span<const uint32_t> objects) {
		for (const uint32_t object : objects) {
			if (contains(object)) {
				removeAt(object);
				--mSize;
			}
		}
		refit();
	}

	void SceneTree::clear() {
		const SceneTreeOptions options = mOptions;
		*this = SceneTree(options);
		mRootsDirty = true;
	}

	SceneTree::Own SceneTree::emptyOwn() {
		Own own{};
		for (int axis = 0; axis < 3; ++axis) {
			own.lo[axis] = kSfeSceneAnywhere;
			own.hi[axis] = -kSfeSceneAnywhere;
		}
		own.reach[0] = own.reach[1] = kSfeSceneAnywhere;
		own.reach[2] = own.reach[3] = -kSfeSceneAnywhere;
		return own;
	}

	void SceneTree::ownTake(Own& own, const SfeTreeItem& item, const Reach& r) {
		if (own.stale) {
			return; // measured again from the copies anyway
		}
		for (int axis = 0; axis < 3; ++axis) {
			own.lo[axis] = (std::min)(own.lo[axis], item.lo[axis]);
			own.hi[axis] = (std::max)(own.hi[axis], item.hi[axis]);
		}
		if (r.reach > 0.f) {
			own.reach[0] = (std::min)(own.reach[0], r.x - r.reach);
			own.reach[1] = (std::min)(own.reach[1], r.z - r.reach);
			own.reach[2] = (std::max)(own.reach[2], r.x + r.reach);
			own.reach[3] = (std::max)(own.reach[3], r.z + r.reach);
		}
		else {
			++own.anywhere;
		}
		const float radius = radiusOf(item.lo, item.hi);
		if (radius > own.largest || own.largestCount == 0) {
			own.largest = radius;
			own.largestCount = 1;
		}
		else if (radius == own.largest) {
			++own.largestCount;
		}
		for (uint32_t bits = item.mask; bits != 0; bits &= bits - 1) {
			++own.kinds[static_cast<size_t>(std::countr_zero(bits))];
		}
	}

	void SceneTree::ownDrop(Own& own, const SfeTreeItem& item, const Reach& r) {
		if (own.stale) {
			return;
		}
		bool edge = false;
		for (int axis = 0; axis < 3; ++axis) {
			edge = edge || item.lo[axis] <= own.lo[axis] || item.hi[axis] >= own.hi[axis];
		}
		if (r.reach > 0.f) {
			edge = edge || r.x - r.reach <= own.reach[0] || r.z - r.reach <= own.reach[1] || r.x + r.reach >= own.reach[2]
				|| r.z + r.reach >= own.reach[3];
		}
		else {
			--own.anywhere;
		}
		if (radiusOf(item.lo, item.hi) >= own.largest && --own.largestCount == 0) {
			edge = true;
		}
		for (uint32_t bits = item.mask; bits != 0; bits &= bits - 1) {
			--own.kinds[static_cast<size_t>(std::countr_zero(bits))];
		}
		own.stale = edge;
	}

	SceneTree::Own SceneTree::ownOf(const uint32_t node) const {
		Own own = emptyOwn();
		const SfeTreeNode& record = mNodes[node];
		for (uint32_t slot = record.firstItem; slot < record.firstItem + record.itemCount; ++slot) {
			ownTake(own, mItems[slot], reachOf(mItems[slot].object));
		}
		return own;
	}

	SceneTree::Aggregate SceneTree::combined(const Own& own, const uint32_t node) const {
		Aggregate a;
		std::copy(std::begin(own.lo), std::end(own.lo), std::begin(a.lo));
		std::copy(std::begin(own.hi), std::end(own.hi), std::begin(a.hi));
		if (own.anywhere > 0) {
			a.reach[0] = a.reach[1] = -kSfeSceneAnywhere;
			a.reach[2] = a.reach[3] = kSfeSceneAnywhere;
		}
		else {
			std::copy(std::begin(own.reach), std::end(own.reach), std::begin(a.reach));
		}
		a.mask = 0;
		for (uint32_t kind = 0; kind < 32; ++kind) {
			a.mask |= own.kinds[kind] > 0 ? 1u << kind : 0u;
		}
		a.largest = own.largest;
		for (const uint32_t child : mNodes[node].children) {
			if (child == kNone) {
				continue;
			}
			const SfeTreeNode& c = mNodes[child];
			for (int axis = 0; axis < 3; ++axis) {
				a.lo[axis] = (std::min)(a.lo[axis], c.lo[axis]);
				a.hi[axis] = (std::max)(a.hi[axis], c.hi[axis]);
			}
			a.reach[0] = (std::min)(a.reach[0], c.reach[0]);
			a.reach[1] = (std::min)(a.reach[1], c.reach[1]);
			a.reach[2] = (std::max)(a.reach[2], c.reach[2]);
			a.reach[3] = (std::max)(a.reach[3], c.reach[3]);
			a.mask |= c.mask;
			a.largest = (std::max)(a.largest, c.largest);
		}
		for (int axis = 0; axis < 3; ++axis) {
			a.lo[axis] = padDown(a.lo[axis]);
			a.hi[axis] = padUp(a.hi[axis]);
		}
		a.reach[0] = padDown(a.reach[0]);
		a.reach[1] = padDown(a.reach[1]);
		a.reach[2] = padUp(a.reach[2]);
		a.reach[3] = padUp(a.reach[3]);
		return a;
	}

	SceneTree::Aggregate SceneTree::measuredOf(const uint32_t node) const {
		return combined(ownOf(node), node);
	}

	void SceneTree::refit() {
		std::vector<Aggregate> fresh;
		for (uint32_t level = 0; level < mOptions.levels; ++level) {
			std::vector<uint32_t> cells = std::move(mQueued[level]);
			mQueued[level].clear();
			if (cells.empty()) {
				continue;
			}
			std::sort(cells.begin(), cells.end());
			// Runs fitted to what is left in them first: a quarter full one to half as long, an empty one given back.
			for (const uint32_t node : cells) {
				mInfo[node].queued = false;
				const uint32_t count = mNodes[node].itemCount;
				const uint32_t capacity = mInfo[node].capacity;
				if (count == 0 && capacity > 0) {
					moveRun(node, 0);
				}
				else if (capacity > kLeastSlots && count * 4 <= capacity) {
					moveRun(node, (std::max)(kLeastSlots, std::bit_ceil(count) * 2));
				}
			}
			fresh.resize(cells.size());
			// A cell whose own copies' measure went stale measured again from them; the rest from what it keeps.
			const auto measure = [&](const size_t i) {
				Own& own = mInfo[cells[i]].own;
				if (own.stale) {
					own = ownOf(cells[i]);
				}
				fresh[i] = combined(own, cells[i]);
			};
			size_t work = 0;
			for (const uint32_t node : cells) {
				work += 8 + (mInfo[node].own.stale ? mNodes[node].itemCount : 0);
			}
			if (work >= kParallelMeasures) {
				Tasks::forEach(cells.size(), measure, 16, "Scene tree: cells measured");
			}
			else {
				for (size_t i = 0; i < cells.size(); ++i) {
					measure(i);
				}
			}
			for (size_t i = 0; i < cells.size(); ++i) {
				const uint32_t node = cells[i];
				SfeTreeNode& record = mNodes[node];
				const bool hasChild = std::any_of(std::begin(record.children), std::end(record.children), [](const uint32_t c) { return c != kNone; });
				if (record.itemCount == 0 && !hasChild) {
					removeNode(node);
					continue;
				}
				const Aggregate& a = fresh[i];
				Aggregate now;
				std::copy(std::begin(record.lo), std::end(record.lo), std::begin(now.lo));
				std::copy(std::begin(record.hi), std::end(record.hi), std::begin(now.hi));
				std::copy(std::begin(record.reach), std::end(record.reach), std::begin(now.reach));
				now.mask = record.mask;
				now.largest = record.largest;
				if (now == a) {
					continue;
				}
				std::copy(std::begin(a.lo), std::end(a.lo), std::begin(record.lo));
				std::copy(std::begin(a.hi), std::end(a.hi), std::begin(record.hi));
				std::copy(std::begin(a.reach), std::end(a.reach), std::begin(record.reach));
				record.mask = a.mask;
				record.largest = a.largest;
				dirtyNode(node);
				if (mInfo[node].parent != kNone) {
					queue(mInfo[node].parent);
				}
			}
		}
	}

	SceneTree::Dirty SceneTree::takeDirty() {
		Dirty dirty;
		dirty.nodes = joined(std::move(mDirtyNodes));
		dirty.items = joined(std::move(mDirtyItems));
		dirty.roots = mRootsDirty;
		mDirtyNodes.clear();
		mDirtyItems.clear();
		mRootsDirty = false;
		return dirty;
	}

	void SceneTree::walk(const View& view, std::vector<uint32_t>& objects, WalkStats* stats) const {
		WalkStats counted;
		std::vector<uint32_t> stack(mRoots.rbegin(), mRoots.rend());
		while (!stack.empty()) {
			const uint32_t node = stack.back();
			stack.pop_back();
			++counted.nodes;
			const SfeTreeNode& record = mNodes[node];
			if (!cellTaken(view, record)) {
				continue;
			}
			++counted.nodesTaken;
			for (uint32_t slot = record.firstItem; slot < record.firstItem + record.itemCount; ++slot) {
				++counted.items;
				if (itemTaken(view, mItems[slot], reachOf(mItems[slot].object))) {
					++counted.itemsTaken;
					objects.push_back(mItems[slot].object);
				}
			}
			for (int c = 7; c >= 0; --c) {
				if (record.children[c] != kNone) {
					stack.push_back(record.children[c]);
				}
			}
		}
		if (stats) {
			*stats = counted;
		}
	}

	bool SceneTree::validate(std::string* why) const {
		const auto fail = [why](const std::string& what) {
			if (why) {
				*why = what;
			}
			return false;
		};
		if (mInfo.size() != mNodes.size()) {
			return fail("side arrays out of step");
		}
		for (const auto& [object, reach] : mReach) {
			if (!contains(object) || !(reach.reach > 0.f)) {
				return fail("a reach kept of copy " + std::to_string(object) + ", which is not in or has none");
			}
		}
		// Every live cell: its key, its parent's link to it, its children's to it, its run, its aggregate.
		std::vector<uint8_t> slotOwned(mItems.size(), 0);
		size_t live = 0;
		size_t items = 0;
		for (uint32_t node = 0; node < mNodes.size(); ++node) {
			const SfeTreeNode& record = mNodes[node];
			const Node& info = mInfo[node];
			if (record.level == kNone) {
				continue;
			}
			++live;
			const auto at = mByKey.find(info.key);
			if (at == mByKey.end() || at->second != node || info.key.level != record.level) {
				return fail("cell " + std::to_string(node) + " is not where its key says");
			}
			if (record.parent != info.parent) {
				return fail("cell " + std::to_string(node) + " tells the GPU another parent than its own");
			}
			if (info.queued) {
				return fail("cell " + std::to_string(node) + " left to be measured");
			}
			if (info.key.level + 1 < mOptions.levels) {
				if (info.parent == kNone || mNodes[info.parent].children[slotOf(info.key)] != node
					|| mInfo[info.parent].key != Key{ info.key.x >> 1, info.key.y >> 1, info.key.z >> 1, info.key.level + 1 }) {
					return fail("cell " + std::to_string(node) + " is not its parent's child");
				}
			}
			else if (info.parent != kNone || std::count(mRoots.begin(), mRoots.end(), node) != 1) {
				return fail("top cell " + std::to_string(node) + " is not a root once");
			}
			bool hasChild = false;
			for (uint32_t c = 0; c < 8; ++c) {
				const uint32_t child = record.children[c];
				if (child == kNone) {
					continue;
				}
				hasChild = true;
				if (child >= mNodes.size() || mNodes[child].level == kNone || mInfo[child].parent != node || slotOf(mInfo[child].key) != c) {
					return fail("cell " + std::to_string(node) + " has a child that is not its own");
				}
			}
			if (record.itemCount == 0 && !hasChild) {
				return fail("cell " + std::to_string(node) + " holds nothing");
			}
			if (record.itemCount > info.capacity || (info.capacity > 0 && (info.capacity < kLeastSlots || !std::has_single_bit(info.capacity)))
				|| (record.itemCount > 0 && info.capacity > kLeastSlots && record.itemCount * 4 <= info.capacity)
				|| static_cast<size_t>(record.firstItem) + info.capacity > mItems.size()) {
				return fail("cell " + std::to_string(node) + " has a run that does not fit what it holds");
			}
			for (uint32_t slot = record.firstItem; slot < record.firstItem + info.capacity; ++slot) {
				if (slotOwned[slot]++) {
					return fail("slot " + std::to_string(slot) + " is in two runs");
				}
				const SfeTreeItem& item = mItems[slot];
				if (slot >= record.firstItem + record.itemCount) {
					if (item.object != kNone) {
						return fail("slot " + std::to_string(slot) + " past its cell's copies holds one");
					}
					continue;
				}
				++items;
				if (item.object >= mWhere.size() || mWhere[item.object].node != node || mWhere[item.object].slot != slot) {
					return fail("slot " + std::to_string(slot) + " holds a copy that is not told of there");
				}
				if (keyOf(item) != info.key) {
					return fail("copy " + std::to_string(item.object) + " is not in the cell of its size and centre");
				}
			}
			if (!(info.own == ownOf(node))) {
				return fail("cell " + std::to_string(node) + " keeps a wrong measure of its own copies");
			}
			const Aggregate a = measuredOf(node);
			Aggregate now;
			std::copy(std::begin(record.lo), std::end(record.lo), std::begin(now.lo));
			std::copy(std::begin(record.hi), std::end(record.hi), std::begin(now.hi));
			std::copy(std::begin(record.reach), std::end(record.reach), std::begin(now.reach));
			now.mask = record.mask;
			now.largest = record.largest;
			if (!(now == a)) {
				return fail("cell " + std::to_string(node) + " does not hold what is under it");
			}
		}
		if (live != mByKey.size() || live + mFreeNodes.size() != mNodes.size()) {
			return fail("cells counted apart from their keys or the freed ones");
		}
		for (const uint32_t node : mFreeNodes) {
			if (mNodes[node].level != kNone) {
				return fail("freed cell " + std::to_string(node) + " still in use");
			}
		}
		for (const uint32_t root : mRoots) {
			if (root >= mNodes.size() || mNodes[root].level != mOptions.levels - 1) {
				return fail("a root is not a top cell");
			}
		}
		if (items != mSize) {
			return fail("copies counted apart from those told of");
		}
		size_t told = 0;
		for (const Where& where : mWhere) {
			told += where.node != kNone ? 1 : 0;
		}
		if (told != mSize) {
			return fail("copies told of apart from those in cells");
		}
		// Every slot is a live cell's or in a freed run, once.
		for (size_t runClass = 0; runClass < mFreeRuns.size(); ++runClass) {
			const uint32_t length = kLeastSlots << runClass;
			for (const uint32_t first : mFreeRuns[runClass]) {
				if (static_cast<size_t>(first) + length > mItems.size()) {
					return fail("a freed run past the slots");
				}
				for (uint32_t slot = first; slot < first + length; ++slot) {
					if (slotOwned[slot]++ || mItems[slot].object != kNone) {
						return fail("freed slot " + std::to_string(slot) + " in use");
					}
				}
			}
		}
		for (size_t slot = 0; slot < mItems.size(); ++slot) {
			if (!slotOwned[slot]) {
				return fail("slot " + std::to_string(slot) + " lost: in no run");
			}
		}
		return true;
	}
}
