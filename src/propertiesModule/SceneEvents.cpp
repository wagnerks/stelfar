#include "propertiesModule/SceneEvents.h"

#include <filesystem>
#include <memory>
#include <mutex>
#include <utility>

#include "core/LoadTrace.h"
#include "renderModule/DeviceThread.h"

namespace SFE::PropertiesModule {
	namespace {
		struct Listener {
			const void* owner = nullptr;
			std::function<void(const SceneLoaded&)> call;
			ToldOn on = ToldOn::World;
			std::string name; // what it takes is timed under
			bool forgotten = false; // under the table's mutex
		};

		// In the order they subscribed. A telling under way holds its own copy of the list, so each is shared: one
		// forgotten while the listeners are being told is marked, and skipped.
		struct Table {
			std::mutex mutex;
			std::vector<std::shared_ptr<Listener>> listeners;
		};

		Table& table() {
			static Table one;
			return one;
		}
	}

	namespace {
		void listen(const void* owner, std::function<void(const SceneLoaded&)> listener, const ToldOn on, std::string name) {
			if (!listener) {
				return;
			}
			auto& all = table();
			std::lock_guard lock(all.mutex);
			all.listeners.push_back(std::make_shared<Listener>(Listener{ owner, std::move(listener), on, std::move(name) }));
		}
	}

	void onSceneLoaded(const void* owner, std::function<void(const SceneLoaded&)> listener, const ToldOn on, const std::source_location from) {
		listen(owner, std::move(listener), on, std::filesystem::path(from.file_name()).stem().string());
	}

	void takeWorld(const void* owner, const char* name, std::function<void()> take) {
		take();
		listen(owner, [take = std::move(take)](const SceneLoaded&) { take(); }, ToldOn::World, name);
	}

	void forgetSceneListeners(const void* owner) {
		auto& all = table();
		std::lock_guard lock(all.mutex);
		std::erase_if(all.listeners, [owner](const std::shared_ptr<Listener>& listener) {
			if (listener->owner != owner) {
				return false;
			}
			listener->forgotten = true;
			return true;
		});
	}

	void emitSceneLoaded(const SceneLoaded& scene) {
		// Told from a copy of the list with no lock held, so a listener may subscribe another, or forget one, as it is told.
		auto& all = table();
		std::vector<std::shared_ptr<Listener>> told;
		{
			std::lock_guard lock(all.mutex);
			told = all.listeners;
		}
		for (const auto& listener : told) {
			// Whether it was forgotten is asked on the thread it is told on, where its owner forgets it.
			const auto tell = [&all, &listener, &scene] {
				bool forgotten = false;
				{
					std::lock_guard lock(all.mutex);
					forgotten = listener->forgotten;
				}
				if (!forgotten) {
					LoadTrace::Step trace(listener->name);
					listener->call(scene);
				}
			};
			if (listener->on == ToldOn::Device) {
				Render::DeviceThread::run(tell, "Scene told to the device");
			}
			else {
				tell();
			}
		}
	}
}
