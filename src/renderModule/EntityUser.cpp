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

		// One of `capacity` entities with `words` in it, 0s after them.
		BufferHandle makeBuffer(RenderHardwareInterface& rhi, const std::vector<EntityUser::Words>& words, const size_t capacity) {
			BufferDesc desc;
			desc.size = capacity * sizeof(EntityUser::Words);
			desc.usage = BufferUsage::Storage;
			desc.cpuAccess = CpuAccess::None;
			desc.debugName = "EntityWords";
			desc.always = "a place for every entity";
			const auto buffer = rhi.createBuffer(desc);
			if (!words.empty()) {
				rhi.updateBuffer(buffer, 0, words.size() * sizeof(EntityUser::Words), words.data());
			}
			return buffer;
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
		if (entity >= mWords.size()) {
			mWords.resize(static_cast<size_t>(entity) + 1, Words{});
		}
		auto& held = mWords[entity];
		if (held == words) {
			return;
		}
		if (held[kKind] != 0 && held[kKind] != words[kKind] && firstTime(held[kKind], words[kKind])) {
			LogsModule::Logger::LOG_ERROR("EntityUser: entity %u's words of kind %u replaced by kind %u's: the later writer wins", entity,
				held[kKind], words[kKind]);
		}
		if (held[kKind] == 0) {
			mKindChanged.push_back(entity);
		}
		held = words;
		mDirty.push_back(entity);
	}

	void EntityUser::clear(const ecss::EntityId entity, const uint32_t kind) {
		std::lock_guard lock(mMutex);
		if (entity >= mWords.size()) {
			return;
		}
		auto& held = mWords[entity];
		if (held[kKind] == 0 || (kind != 0 && held[kKind] != kind)) {
			return;
		}
		held = {};
		mDirty.push_back(entity);
		mKindChanged.push_back(entity);
	}

	EntityUser::Words EntityUser::get(const ecss::EntityId entity) const {
		std::lock_guard lock(mMutex);
		return entity < mWords.size() ? mWords[entity] : Words{};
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
		// What was written before is in it, nothing left to send. The room to spare is the buffer's alone, never the
		// store's: a store grown to it would be given more on top each time the buffer is made anew.
		mCapacity = capacityFor(mWords.size());
		mBuffer = makeBuffer(rhi, mWords, mCapacity);
		mDirty.clear();
		mStaged = {};
	}

	void EntityUser::stage() {
		std::lock_guard lock(mMutex);
		if (!mRhi || mDirty.empty()) {
			return;
		}
		if (mStaged.whole || mWords.size() > mCapacity) {
			// An id past the buffer: the whole store into one that holds it.
			if (mWords.size() > mCapacity) {
				mCapacity = capacityFor(mWords.size());
			}
			mStaged = { {}, mWords, true };
			mDirty.clear();
			return;
		}
		for (const auto& [first, count] : runsOf(std::exchange(mDirty, {}))) {
			mStaged.runs.emplace_back(first, count);
			mStaged.words.insert(mStaged.words.end(), mWords.begin() + first, mWords.begin() + first + count);
		}
	}

	void EntityUser::upload() {
		std::lock_guard lock(mMutex);
		if (!mRhi) {
			return;
		}
		auto staged = std::exchange(mStaged, {});
		if (staged.whole) {
			// The RHI keeps the old one until the frames that may bind it have finished; RenderSystem writes binding 37
			// again as the id changes.
			mRhi->destroyBuffer(mBuffer);
			mBuffer = makeBuffer(*mRhi, staged.words, mCapacity);
			return;
		}
		size_t at = 0;
		for (const auto& [first, count] : staged.runs) {
			mRhi->updateBuffer(mBuffer, static_cast<size_t>(first) * sizeof(Words), static_cast<size_t>(count) * sizeof(Words), staged.words.data() + at);
			at += count;
		}
	}

	void EntityUser::destroy() {
		letGoOfDevice();
		std::lock_guard lock(mMutex);
		mWords.clear();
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
