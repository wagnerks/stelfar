#include "renderModule/WhileUsed.h"

#include <algorithm>
#include <mutex>

#include "core/Params.h"

namespace SFE::Render {
	namespace {
		float& kIdleSeconds = Params::value("Memory", "idleSeconds", 20.f,
			{ "How long what is kept on the device only while it is used stays there unused, seconds", 1.f, 120.f });

		struct Book {
			std::mutex mutex; // the list: a pass is made and let go of on other threads too
			std::vector<IdleKept*> kept;
			double now = 0.0;
		};
		Book& book() {
			static Book book;
			return book;
		}
	}

	IdleKept::IdleKept(std::string name) : mName(std::move(name)) {
		auto& all = book();
		std::lock_guard lock(all.mutex);
		all.kept.push_back(this);
	}

	IdleKept::~IdleKept() {
		auto& all = book();
		std::lock_guard lock(all.mutex);
		std::erase(all.kept, this);
	}

	void IdleKept::used() {
		mUsed = book().now;
	}

	size_t IdleKept::sweep(const double now) {
		auto& all = book();
		std::lock_guard lock(all.mutex);
		all.now = now;
		size_t gone = 0;
		for (auto* one : all.kept) {
			if (one->made() && now - one->mUsed > static_cast<double>(kIdleSeconds)) {
				one->letGoOf();
				++gone;
			}
		}
		return gone;
	}

	std::vector<IdleKept::Seen> IdleKept::all() {
		auto& all = book();
		std::lock_guard lock(all.mutex);
		std::vector<Seen> seen;
		seen.reserve(all.kept.size());
		for (const auto* one : all.kept) {
			seen.push_back({ one->mName, one->made(), all.now - one->mUsed });
		}
		return seen;
	}
}
