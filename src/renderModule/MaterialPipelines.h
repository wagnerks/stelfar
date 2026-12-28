#pragma once

#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "multithreading/Tasks.h"
#include "renderModule/Held.h"

namespace SFE::Render {
	// The pipelines a pass makes as the scene's materials call for them, each by its key. While the world first shown is
	// still loading (Pending) one asked for is made at once; from then on it is made on a worker, and no frame waits for a
	// shader to compile: what is asked for meanwhile is told of as being made, and the pass draws something else in its place,
	// or nothing. Those being made are counted in Pending ("shaders"). The device's thread.
	class MaterialPipelines {
	public:
		// What one is made of, held as long as it: its shaders and itself (empty: it cannot be made, and is not tried again).
		struct Made {
			std::vector<Held<ShaderModuleHandle>> shaders;
			Held<PipelineHandle> pipeline;
		};
		// Run on whichever thread: it holds what it needs by value.
		using Make = std::function<Made()>;
		struct Got {
			PipelineHandle pipeline{};
			bool making = false; // on its way: ask again in a later frame
		};

		MaterialPipelines() = default;
		~MaterialPipelines();
		MaterialPipelines(const MaterialPipelines&) = delete;
		MaterialPipelines& operator=(const MaterialPipelines&) = delete;

		// Before the pass asks for any in a frame: those made since are there from now on.
		void frame();
		Got get(const std::string& key, const Make& make);
		// The one of `key` as it stands: none if it was never asked for or is still being made.
		PipelineHandle made(const std::string& key) const;
		size_t making() const { return mMaking.size(); }

		// Whether what is asked for is made on the workers: once the world first shown was whole (frame), or as a check sets it.
		static bool inBackground();
		static void setInBackground(bool on);

	private:
		struct Making {
			Tasks::Future<Made> work;
			Made made;
			bool taken = false; // from the worker; the device may still have it to finish (pipelineMade)
		};
		std::unordered_map<std::string, Made> mMade;
		std::unordered_map<std::string, Making> mMaking;
	};
}
