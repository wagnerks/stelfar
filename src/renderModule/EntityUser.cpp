#include "renderModule/EntityUser.h"

#include "renderModule/BufferRoom.h"
#include <algorithm>
#include <set>

#include "logsModule/logger.h"

namespace SFE::Render {
	namespace {
		constexpr size_t kLeastCapacity = 4096;

		// What has been said already, for every store: each fault once a run, not once a frame.
		std::mutex sSaidMutex;
		std::set<std::pair<uint32_t, uint32_t>> sSaid;

		bool firstTime(const uint32_t first, const uint32_t second) {
			std::lock_guard lock(sSaidMutex);
			return sSaid.insert({ first, second }).second;
		}

		// Entities a buffer holds for `entities` ids: a quarter to spare, 4096 the least.
		size_t capacityFor(const size_t entities) {
			return roomWithSpare(entities, kLeastCapacity);
		}

		// One of `capacity` entities, what is in it not said.
		BufferHandle makeBuffer(RenderHardwareInterface& rhi, const size_t capacity) {
			BufferDesc desc;
			desc.size = capacity * sizeof(EntityUser::Words);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = "EntityWords";
			desc.always = "a place for every entity";
			return rhi.createBuffer(desc);
		}
	}

	static_assert(sizeof(EntityUser::Words) == 32, "two uvec4 an entity, as g_buffer.vs reads them");

	EntityUser& EntityUser::instance() {
		static EntityUser words;
		return words;
	}

	void EntityUser::set(const ecss::EntityId entity, const Words& words) {
		if (words[kKind] == 0) {
			if (firstTime(0, 0)) {
				LogsModule::Logger::LOG_ERROR("EntityUser: words of kind 0 for entity %u: a writer's kind is a nonzero number of its own; ignored", entity);
			}
			return;
		}
		if (entity == ecss::INVALID_ID) {
			return;
		}
		std::lock_guard lock(mMutex);
		mEnd = (std::max)(mEnd, static_cast<size_t>(entity) + 1);
		auto& held = mWords.take(entity);
		if (held == words) {
			return;
		}
		if (held[kKind] != 0 && held[kKind] != words[kKind] && firstTime(held[kKind], words[kKind])) {
			LogsModule::Logger::LOG_ERROR("EntityUser: entity %u's words of kind %u replaced by kind %u's: the later writer wins", entity,
				held[kKind], words[kKind]);
		}
		if (held[kKind] != words[kKind]) {
			mKindChanged.push_back(entity);
		}
		held = words;
		mDirty.push_back(entity);
	}

	void EntityUser::clear(const ecss::EntityId entity, const uint32_t kind) {
		std::lock_guard lock(mMutex);
		const auto* held = mWords.find(entity);
		if (!held || (kind != 0 && (*held)[kKind] != kind)) {
			return;
		}
		mWords.erase(entity);
		mDirty.push_back(entity);
		mKindChanged.push_back(entity);
	}

	EntityUser::Words EntityUser::get(const ecss::EntityId entity) const {
		std::lock_guard lock(mMutex);
		const auto* held = mWords.find(entity);
		return held ? *held : Words{};
	}

	std::vector<ecss::EntityId> EntityUser::takeKindChanges() {
		std::lock_guard lock(mMutex);
		return std::exchange(mKindChanged, {});
	}

	void EntityUser::create(RenderHardwareInterface& rhi) {
		std::lock_guard lock(mMutex);
		if (mRhi) {
			LogsModule::Logger::LOG_ERROR("EntityUser: made a second time; the first stands");
			return;
		}
		mRhi = &rhi;
		// What was written before is in it, nothing left to send.
		mCapacity = capacityFor(mEnd);
		stageAll();
		send(std::exchange(mStaged, {}));
	}

	void EntityUser::stageAll() {
		mDirty.clear();
		mStaged = {};
		mStaged.whole = true;
		mStaged.end = mEnd;
		for (size_t index = 0; index < mWords.pages(); ++index) {
			const auto* words = mWords.page(index);
			const size_t first = index * mWords.kPageSize;
			if (!words || first >= mEnd) {
				continue;
			}
			const size_t count = (std::min)(size_t{ mWords.kPageSize }, mEnd - first);
			mStaged.runs.emplace_back(static_cast<uint32_t>(first), static_cast<uint32_t>(count));
			mStaged.words.insert(mStaged.words.end(), words, words + count);
		}
	}

	void EntityUser::stage() {
		std::lock_guard lock(mMutex);
		if (!mRhi || mDirty.empty()) {
			return;
		}
		if (mStaged.whole || mEnd > mCapacity) {
			// An id past the buffer: every word into one that holds it.
			if (mEnd > mCapacity) {
				mCapacity = capacityFor(mEnd);
			}
			stageAll();
			return;
		}
		for (const auto& [first, count] : runsOf(std::exchange(mDirty, {}))) {
			mStaged.runs.emplace_back(first, count);
			for (uint32_t id = first; id < first + count; ++id) {
				const auto* held = mWords.find(id);
				mStaged.words.push_back(held ? *held : Words{});
			}
		}
	}

	void EntityUser::upload() {
		std::lock_guard lock(mMutex);
		if (!mRhi) {
			return;
		}
		send(std::exchange(mStaged, {}));
	}

	void EntityUser::send(const Staged& staged) {
		const auto put = [&](const size_t first, const size_t count, const Words* words) {
			mRhi->updateBuffer(mBuffer, first * sizeof(Words), count * sizeof(Words), words);
		};
		if (staged.whole) {
			// The RHI keeps the old one until the frames that may bind it have finished; RenderSystem writes binding 37
			// again as the id changes.
			if (mBuffer) {
				mRhi->destroyBuffer(mBuffer);
			}
			mBuffer = makeBuffer(*mRhi, mCapacity);
			// Nobody's words between the runs.
			static const std::vector<Words> kNone(mWords.kPageSize, Words{});
			size_t at = 0;
			const auto clearTo = [&](const size_t end) {
				for (; at < end; at += (std::min)(kNone.size(), end - at)) {
					put(at, (std::min)(kNone.size(), end - at), kNone.data());
				}
			};
			for (const auto& [first, count] : staged.runs) {
				clearTo(first);
				at = static_cast<size_t>(first) + count;
			}
			clearTo(staged.end);
		}
		size_t at = 0;
		for (const auto& [first, count] : staged.runs) {
			put(first, count, staged.words.data() + at);
			at += count;
		}
	}

	void EntityUser::destroy() {
		letGoOfDevice();
		std::lock_guard lock(mMutex);
		mWords.clear();
		mEnd = 0;
		mKindChanged.clear();
	}
	void EntityUser::letGoOfDevice() {
		std::lock_guard lock(mMutex);
		if (mRhi && mBuffer) {
			mRhi->destroyBuffer(mBuffer);
		}
		mBuffer = {};
		mRhi = nullptr;
		mCapacity = 0;
		mDirty.clear();
		mStaged = {};
	}

	BufferHandle EntityUser::buffer() const {
		std::lock_guard lock(mMutex);
		return mBuffer;
	}

	size_t EntityUser::capacity() const {
		std::lock_guard lock(mMutex);
		return mCapacity;
	}

	std::vector<std::pair<uint32_t, uint32_t>> EntityUser::pendingRuns() const {
		std::lock_guard lock(mMutex);
		return runsOf(mDirty);
	}

	std::vector<std::pair<uint32_t, uint32_t>> EntityUser::runsOf(std::vector<uint32_t> ids) {
		std::sort(ids.begin(), ids.end());
		ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
		std::vector<std::pair<uint32_t, uint32_t>> runs;
		for (const auto id : ids) {
			if (!runs.empty() && runs.back().first + runs.back().second == id) {
				++runs.back().second;
			}
			else {
				runs.emplace_back(id, 1u);
			}
		}
		return runs;
	}
}
