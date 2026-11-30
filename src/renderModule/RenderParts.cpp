#include "RenderParts.h"

#include <algorithm>
#include <vector>

#include "core/Engine.h"
#include "core/Params.h"
#include "multithreading/ThreadPool.h"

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
		FuturesBunch recorded;
		recorded.reserve(count - 1);
		for (uint32_t part = 1; part < count; ++part) {
			recorded.add(ThreadPool::instance()->addTask<WorkerType::RENDER>([&record, &parts, rhi, part] {
				record(part, parts[part]);
				rhi->endPart(parts[part]);
			}, "Record part"));
		}
		record(0, parts[0]);
		rhi->endPart(parts[0]);
		recorded.waitAll();
	}

	uint32_t partsFor(const size_t weight, const size_t grain) {
		static int& most = Params::value("Render", "partsMost", 4, { .help = "The most parts a render pass's draws are "
			"recorded in at once (recordParts): this thread and as many render workers less one; 1 records them all here, "
			"as one list." , .min = 1.f, .max = 16.f });
		const size_t parts = grain > 0 ? weight / grain : 1;
		return static_cast<uint32_t>(std::clamp<size_t>(parts, 1, static_cast<size_t>((std::max)(most, 1))));
	}
}
