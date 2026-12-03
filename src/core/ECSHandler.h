#pragma once
#include "containersModule/Singleton.h"
#include "ecss/Registry.h"
#include "systemsModule/SystemManager.h"
#include "core/WorldGuard.h"

namespace SFE::SystemsModule {
	class RenderSystem;
}

// The world: the registry and the systems. Closed while the device's thread records a frame (WorldGuard): a read then is
// said in the error log, the render system itself excepted, whose is the frame.
class ECSHandler final : public SFE::Singleton<ECSHandler> {
public:
	template<class SystemType>
	inline static SystemType* getSystem() {
		if constexpr (!std::is_same_v<std::remove_cv_t<SystemType>, SFE::SystemsModule::RenderSystem>) {
			if (SFE::WorldGuard::tClosed) [[unlikely]] {
				SFE::WorldGuard::reached("ECSHandler::getSystem");
			}
		}
		return instance()->mSystemManager.getSystem<SystemType>();
	}

	inline static ecss::SystemManager& systemManager() {
		guard("ECSHandler::systemManager");
		return instance()->mSystemManager;
	}

	inline static ecss::Registry<>& registry() {
		guard("ECSHandler::registry");
		return instance()->mRegistry;
	}

	template<typename CompType, class ...Args>
	inline static CompType* addComponent(ecss::EntityId entity, Args&&... args) {
		guard("ECSHandler::addComponent");
		return instance()->mRegistry.addComponent<CompType>(entity, std::forward<Args>(args)...);
	}

	template<typename CompType>
	inline static void removeComponent(ecss::EntityId entity) {
		guard("ECSHandler::removeComponent");
		instance()->mRegistry.destroyComponent<CompType>(entity);
	}

	template<typename CompType>
	inline static void removeComponent(std::vector<ecss::EntityId>& entities) {
		guard("ECSHandler::removeComponent");
		instance()->mRegistry.destroyComponent<CompType>(entities);
	}

	// The same as the registry's own: either way the registry's destroy listener sends ENTITY_DESTROYED.
	inline static void destroyEntity(ecss::EntityId entity) {
		guard("ECSHandler::destroyEntity");
		instance()->mRegistry.destroyEntity(entity);
	}

	inline static void destroyEntities(std::vector<ecss::EntityId>& entities) {
		guard("ECSHandler::destroyEntities");
		instance()->mRegistry.destroyEntities(entities);
	}

private:
	inline static void guard(const char* what) {
		if (SFE::WorldGuard::tClosed) [[unlikely]] {
			SFE::WorldGuard::reached(what);
		}
	}

	// The registry outlives the systems: ~SystemManager joins the tick threads, and a system's destructor may still
	// walk entities.
	ecss::Registry<> mRegistry;
	ecss::SystemManager mSystemManager;
};
