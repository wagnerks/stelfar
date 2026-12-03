#include "RenderParts.h"

#include <algorithm>
#include <vector>

#include "core/Engine.h"
#include "core/Params.h"
#include "core/WorldGuard.h"
#include "multithreading/Tasks.h"

namespace SFE::Render {
	void recordParts(const CommandListHandle cmd, const uint32_t count, const std::function<void(uint32_t part, CommandListHandle list)>& record) {
		auto* rhi = Engine::instance()->rhi();
		std::vector<CommandListHandle> parts(count, cmd);
		if (count <= 1 || rhi->gpuShaderMarks.load(std::memory_order_relaxed) || !rhi->beginParts(cmd, count, parts.data())) {
			for (uint32_t part = 0; part < count; ++part) {
				record(part, cmd);
			}
			return;
		}
		// A part recorded on a worker reads no more of the world than the pass may where it records (WorldGuard).
		const auto recordPart = [&record, &parts, rhi, closed = WorldGuard::tClosed](const uint32_t part) {
			WorldGuard::Scope world(closed);
			record(part, parts[part]);
			rhi->endPart(parts[part]);
		};
		// A frame capture records them here, one after another, so the frame's work is done in the same order on every run.
		if (Engine::instance()->capturingFrame()) {
			for (uint32_t part = 0; part < count; ++part) {
				recordPart(part);
			}
			return;
		}
		std::vector<Tasks::Handle> recorded;
		recorded.reserve(count - 1);
		for (uint32_t part = 1; part < count; ++part) {
			auto task = Tasks::run([&recordPart, part] { recordPart(part); }, Tasks::Priority::High, "Record part");
			if (task.valid()) {
				recorded.push_back(std::move(task));
			}
			else {
				recordPart(part); // the workers are stopping
			}
		}
		recordPart(0);
		for (const auto& part : recorded) {
			part.wait();
		}
	}

	uint32_t partsFor(const size_t weight, const size_t grain) {
		static int& most = Params::value("Render", "partsMost", 4, { .help = "The most parts a render pass's draws are "
			"recorded in at once (recordParts): this thread and as many render workers less one; 1 records them all here, "
			"as one list." , .min = 1.f, .max = 16.f });
		const size_t parts = grain > 0 ? weight / grain : 1;
		return static_cast<uint32_t>(std::clamp<size_t>(parts, 1, static_cast<size_t>((std::max)(most, 1))));
	}
}
