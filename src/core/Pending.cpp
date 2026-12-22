#include "Pending.h"

#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <utility>

#include <json/value.h>
#include <json/writer.h>

namespace SFE::Pending {
	namespace {
		struct Told {
			std::string name;
			Count count;
			TakesIn takesIn;
		};
		struct Registry {
			std::mutex mutex; // the sources made and gone on any thread, asked on the main one
			std::map<uint64_t, Told> sources;
			uint64_t made = 0;
			State state;
		};
		// Never freed: a static part's Source may go after everything else at the end of the run.
		Registry& registry() {
			static auto* one = new Registry;
			return *one;
		}

		std::atomic<uint64_t> gNow{ 0 };      // the main thread's frame
		std::atomic<uint64_t> gDrawing{ 0 };  // the frame the device's thread records
		std::atomic<uint64_t> gRecorded{ 0 }; // the last it was done recording
	}

	Source::Source(std::string name, Count count, TakesIn takesIn) {
		auto& r = registry();
		std::lock_guard lock(r.mutex);
		mId = ++r.made;
		r.sources.emplace(mId, Told{ std::move(name), std::move(count), std::move(takesIn) });
	}

	Source::~Source() {
		if (mId != 0) {
			auto& r = registry();
			std::lock_guard lock(r.mutex);
			r.sources.erase(mId);
		}
	}

	Source::Source(Source&& other) noexcept : mId(std::exchange(other.mId, 0)) {}

	Source& Source::operator=(Source&& other) noexcept {
		if (this != &other) {
			// The word this told goes with it.
			Source gone(std::move(*this));
			mId = std::exchange(other.mId, 0);
		}
		return *this;
	}

	void frame() {
		auto& r = registry();
		// Held while they are asked: a source going on another thread waits for its count to be done with.
		std::lock_guard lock(r.mutex);
		const uint64_t frame = r.state.frame + 1;
		gNow.store(frame);
		// Asked before any system of this frame runs, a count takes in the frame before at most.
		const uint64_t before = frame - 1;
		std::map<std::string, Part> byName;
		for (const auto& [id, told] : r.sources) {
			auto [at, made] = byName.try_emplace(told.name);
			auto& part = at->second;
			if (made) {
				part.name = told.name;
				part.takesIn = before;
			}
			// The frame first, then the count: a part that writes its count before the frame it takes in is never told by a
			// count older than that frame.
			const uint64_t takesIn = told.takesIn ? told.takesIn() : kCurrent;
			part.left += told.count ? told.count() : 0;
			part.takesIn = (std::min)(part.takesIn, takesIn);
		}
		bool any = false;
		r.state.parts.clear();
		r.state.takesIn = before;
		for (auto& [name, part] : byName) {
			any = any || part.left > 0;
			r.state.takesIn = (std::min)(r.state.takesIn, part.takesIn);
			r.state.parts.push_back(std::move(part));
		}
		r.state.frame = frame;
		r.state.quiet = any ? 0 : r.state.quiet + 1;
	}

	uint64_t now() {
		return gNow.load();
	}

	void recording(const uint64_t frame) {
		gDrawing.store(frame);
	}

	void recorded(const uint64_t frame) {
		gRecorded.store(frame);
	}

	uint64_t drawn() {
		return gDrawing.load();
	}

	uint64_t onDevice(const uint64_t looked) {
		return onDevice(looked, gRecorded.load());
	}

	uint64_t onDevice(const uint64_t looked, const uint64_t recorded) {
		return looked == 0 || looked < recorded ? kCurrent : looked;
	}

	State state() {
		auto& r = registry();
		std::lock_guard lock(r.mutex);
		return r.state;
	}

	bool loadedSince(const uint64_t changed) {
		const State now = state();
		return now.takesIn > changed
			&& std::none_of(now.parts.begin(), now.parts.end(), [](const Part& part) { return part.left > 0; });
	}

	std::string json() {
		const State now = state();
		Json::Value out;
		out["frame"] = static_cast<Json::UInt64>(now.frame);
		out["quiet"] = static_cast<Json::UInt64>(now.quiet);
		out["takesIn"] = static_cast<Json::UInt64>(now.takesIn);
		auto& left = out["left"];
		left = Json::objectValue;
		auto& behind = out["behind"];
		behind = Json::objectValue;
		for (const auto& part : now.parts) {
			left[part.name] = static_cast<Json::UInt64>(part.left);
			if (now.frame > 0 && part.takesIn + 1 < now.frame) {
				behind[part.name] = static_cast<Json::UInt64>(now.frame - 1 - part.takesIn);
			}
		}
		Json::StreamWriterBuilder writer;
		writer["indentation"] = "";
		return Json::writeString(writer, out);
	}
}
