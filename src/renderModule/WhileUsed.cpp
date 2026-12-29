#include "renderModule/WhileUsed.h"

#include <algorithm>
#include <map>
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

	double IdleKept::idleSeconds() {
		return kIdleSeconds;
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
		std::map<std::string, Seen> seen;
		for (const auto* one : all.kept) {
			auto& kind = seen[one->mName];
			kind.name = one->mName;
			++kind.count;
			if (one->made()) {
				const double idle = all.now - one->mUsed;
				kind.idle = kind.made++ ? (std::min)(kind.idle, idle) : idle;
			}
		}
		std::vector<Seen> listed;
		for (auto& [name, kind] : seen) {
			listed.push_back(std::move(kind));
		}
		return listed;
	}

	std::vector<std::string> madeForGoodUnsaid(const std::vector<RenderHardwareInterface::TextureGroup>& textures,
		const std::vector<RenderHardwareInterface::BufferGroup>& buffers) {
		constexpr uint64_t kWorth = 64 * 1024;
		std::vector<std::string> unsaid;
		const auto look = [&](const auto& groups) {
			for (const auto& group : groups) {
				if (group.kept.empty() && group.bytes >= kWorth) {
					unsaid.push_back(group.name);
				}
			}
		};
		look(textures);
		look(buffers);
		return unsaid;
	}
}
