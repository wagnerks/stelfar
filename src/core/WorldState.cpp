#include "core/WorldState.h"

#include <algorithm>
#include <mutex>

namespace SFE {
	namespace {
		struct Named {
			const void* at = nullptr;
			std::function<void()> back;
		};
		struct Table {
			std::mutex mutex;
			std::vector<Named> named;
		};
		// Made by the first to be named, whichever file's variables come first; never freed: a static's own end may come after.
		Table& table() {
			static auto* one = new Table;
			return *one;
		}
	}

	void WorldState::add(const void* at, std::function<void()> back) {
		auto& all = table();
		std::lock_guard lock(all.mutex);
		if (at && std::any_of(all.named.begin(), all.named.end(), [at](const Named& one) { return one.at == at; })) {
			return;
		}
		all.named.push_back({ at, std::move(back) });
	}

	void WorldState::reset() {
		auto& all = table();
		std::vector<Named> named;
		{
			std::lock_guard lock(all.mutex);
			named = all.named;
		}
		for (const auto& one : named) {
			one.back();
		}
	}

	size_t WorldState::count() {
		auto& all = table();
		std::lock_guard lock(all.mutex);
		return all.named.size();
	}
}
