#include "MaterialPipelines.h"

#include <atomic>
#include <utility>

#include "core/Engine.h"
#include "core/Pending.h"

namespace SFE::Render {
	namespace {
		std::atomic<bool> gInBackground{ false };
		std::atomic<size_t> gMaking{ 0 };
		std::atomic<uint64_t> gLookedOn{ 0 };
		const Pending::Source gPending("shaders", [] { return gMaking.load(); }, [] { return Pending::onDevice(gLookedOn.load()); });
	}

	bool MaterialPipelines::inBackground() {
		return gInBackground.load(std::memory_order_relaxed);
	}

	void MaterialPipelines::setInBackground(const bool on) {
		gInBackground.store(on, std::memory_order_relaxed);
	}

	MaterialPipelines::~MaterialPipelines() {
		gMaking -= mMaking.size(); // each waited for as it goes (Tasks::Future)
	}

	void MaterialPipelines::frame() {
		// All the first frame asked for is there: the world is shown.
		if (!inBackground() && Pending::loadedSince(1)) {
			setInBackground(true);
		}
		const auto* rhi = Engine::instance()->rhi();
		for (auto it = mMaking.begin(); it != mMaking.end();) {
			auto& one = it->second;
			if (!one.taken && one.work.ready()) {
				one.made = one.work.get();
				one.taken = true;
			}
			if (!one.taken || (one.made.pipeline && rhi && rhi->pipelineMade(one.made.pipeline) == RenderHardwareInterface::PipelineMade::Pending)) {
				++it;
				continue;
			}
			mMade.emplace(it->first, std::move(one.made));
			it = mMaking.erase(it);
			--gMaking;
		}
		gLookedOn.store(Pending::drawn());
	}

	MaterialPipelines::Got MaterialPipelines::get(const std::string& key, const Make& make) {
		if (const auto it = mMade.find(key); it != mMade.end()) {
			return { it->second.pipeline };
		}
		if (mMaking.contains(key)) {
			return { {}, true };
		}
		if (inBackground()) {
			// None is started while the workers stop.
			if (auto work = Tasks::async(make, Tasks::Priority::Normal, "Material's shaders"); work.valid()) {
				mMaking[key].work = std::move(work);
				++gMaking;
				return { {}, true };
			}
		}
		return { mMade.emplace(key, make()).first->second.pipeline };
	}

	PipelineHandle MaterialPipelines::made(const std::string& key) const {
		const auto it = mMade.find(key);
		return it != mMade.end() ? it->second.pipeline.get() : PipelineHandle{};
	}
}
