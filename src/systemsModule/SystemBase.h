#pragma once

#include <algorithm>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <thread>
#include <typeinfo>

#include "ecss/Types.h"
#include <vector>

#include "TasksManager.h"
#include "containersModule/SparseSet.h"
#include "multithreading/Tasks.h"

namespace ecss {
	// Each type's number, given at its first touch, on whatever thread that is: two types touched at once on two threads
	// must still get two.
	class SystemTypeCounter {
		using SystemType = uint16_t;
		inline static std::atomic<SystemType> mCounter{ 0 };

	public:
		template <class U>
		static SystemType type() {
			static const SystemType STATIC_TYPE_ID{ mCounter.fetch_add(1, std::memory_order_relaxed) };
			return STATIC_TYPE_ID;
		}
	};

	class System : public SFE::SystemsModule::TaskWorker {
		friend class SystemManager;

	public:
		virtual ~System() = default;
		virtual void update(float dt) {}
		virtual void debugUpdate(float dt) {}
		virtual void updateAsync(const std::vector<SectorId>& entitiesToProcess) {}
		// The jobs of its own (Tasks) waited for, before any of the systems goes: one may work on another system, which goes
		// before this one. None is begun after.
		virtual void finishJobs() {}

		virtual void* getDebugData() { return nullptr; }
	protected:
		System(std::initializer_list<SFE::SystemsModule::TaskType> types) : TaskWorker(std::move(types)) {}
		System() = default;

		void setTick(float ticks) {
			mTicks = ticks;
		}

		float getTicks() const {
			return mTicks;
		}

		virtual void sync() {
			std::vector<ecss::SectorId> newEntities;
			for (auto& [mutex, container] : mUpdatedEntities) {
				mutex.lock();
				for (auto entity : container) {
					newEntities.push_back(entity);
				}
				container.clear();
				mutex.unlock();
			}

			mEntitiesToProcess.clear();
			if (!newEntities.empty()) {
				std::sort(newEntities.begin(), newEntities.end());
				mEntitiesToProcess.reserve(newEntities.size());
				mEntitiesToProcess.push_back(newEntities[0]);

				for (auto i = 1; i < newEntities.size(); i++) {
					if (newEntities[i - 1] != newEntities[i]) {
						mEntitiesToProcess.push_back(newEntities[i]);
					}
				}
			}
			mEntitiesToProcess.shrink_to_fit();
		}

		virtual void onNotify() {
			// mIsWorking only changes under mMutex, together with the worker's last sync. A notification
			// either reaches the running worker's next sync or finds it finished and starts a new one.
			// Setting it after releasing the lock left a window where both sides assumed the other would
			// pick the entity up, and one was silently never processed -- a random object missing from
			// the octree for the rest of the run.
			std::unique_lock lock(mMutex);
			if (mIsWorking || mAsyncStopped) {
				return;
			}
			sync();
			if (mEntitiesToProcess.empty()) {
				return;
			}
			mIsWorking = true;
			lock.unlock();

			const auto started = SFE::Tasks::run([this] {
				for (;;) {
					updateAsync(mEntitiesToProcess);
					std::unique_lock workerLock(mMutex);
					sync();
					if (mEntitiesToProcess.empty() || mAsyncStopped) {
						mIsWorking = false;
						return;
					}
				}
			}, SFE::Tasks::Priority::Normal, typeid(*this).name());
			// Workers that are stopping take no task; nothing would ever clear the flag and stopAsync would wait forever.
			if (!started.valid()) {
				std::unique_lock failLock(mMutex);
				mIsWorking = false;
			}
		}

		// The pool task above calls back into this system, so the system must not be deleted while one is queued or
		// running. Turns away new async work and waits for the current worker to finish its batch.
		void stopAsync() {
			for (;;) {
				{
					std::unique_lock lock(mMutex);
					mAsyncStopped = true;
					if (!mIsWorking) {
						return;
					}
				}
				std::this_thread::yield();
			}
		}

		void notify(SFE::SystemsModule::Task task) override {
			auto& entities = mUpdatedEntities[task.type];
			
			entities.mutex.lock();
			entities.entities.push_back(task.entity);
			entities.mutex.unlock();

			onNotify();
		}
	
	protected:
		struct EntitiesContainer {
			EntitiesContainer() = default;
			EntitiesContainer(const EntitiesContainer& other) {}
			EntitiesContainer(EntitiesContainer&& other) noexcept {}

			EntitiesContainer& operator=(const EntitiesContainer& other) {
				if (this == &other)
					return *this;
				return *this;
			}

			EntitiesContainer& operator=(EntitiesContainer&& other) noexcept {
				if (this == &other)
					return *this;
				return *this;
			}

			std::shared_mutex mutex;
			std::vector<SectorId> entities;
		};

		SFE::SparseSet<EntitiesContainer, SFE::SystemsModule::TaskType> mUpdatedEntities;

		std::vector<SectorId> mEntitiesToProcess;

		float mTicks = -1.f;

	private:
		std::atomic_bool mIsWorking = false;
		bool mAsyncStopped = false; // under mMutex
		std::shared_mutex mMutex;
	};
}
