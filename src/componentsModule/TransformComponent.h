#pragma once

#include <functional>

#include "mathModule/Forward.h"
#include "mathModule/Quaternion.h"

#include "componentsModule/ComponentBase.h"

namespace SFE::ComponentsModule {
	/**
	 * @brief Position, rotation and scale of one entity.
	 *
	 * Trivially copyable, and worth keeping that way: this is the component every frame walks,
	 * so it is the one whose array benefits most from ecss relocating sectors with a memmove
	 * instead of a move constructor per element.
	 *
	 * TransformSystem's worker reloads it while the main thread sets values, reloads the camera and
	 * reads what it set last, so everything goes by a lock striped by entity and kept outside the
	 * component, and what is read is a copy, whole: the matrix before the reload or after it. What
	 * reads many of them many times over keeps the copy, or reads the TransformMatComp one the
	 * worker publishes.
	 *
	 * A new one is dirty and tells no one: the registry's add listener tells TransformSystem once
	 * it is stored (Core::init).
	 */
	class TransformComponent : public ecss::ComponentInterface {
	public:
		TransformComponent(ecss::SectorId id) : ComponentInterface(id) {}

		Math::Vec3 getPos(bool global = false) const;
		void setX(float x);
		void setY(float y);
		void setZ(float z);

		void setPos(const Math::Vec3& pos);

		Math::Vec3 getRotate() const;
		void setPitch(float x);
		void setYaw(float y);
		void setRoll(float z);
		void setRotate(const Math::Vec3& rotate);

		Math::Vec3 getScale() const;
		Math::Vec3 getGlobalScale() const;

		void setScaleX(float x);
		void setScaleY(float y);
		void setScaleZ(float z);
		void setScale(const Math::Vec3& scale);

		Math::Mat4 getTransform() const;
		void setTransform(const Math::Mat4& transform);

		Math::Mat4 getRotationMatrix() const;
		Math::Quaternion<float> getQuaternion() const;
		Math::Mat4 getViewMatrix() const;

		Math::Vec3 getRight() const;
		Math::Vec3 getUp() const;
		Math::Vec3 getBackward() const;
		Math::Vec3 getForward() const;

		void reloadTransform();

		void markDirty();
		bool isDirty() const;

	private:
		// Writes a value and raises the flag under the lock, then notifies TransformSystem.
		void change(const std::function<void()>& write);
		// Of the values as they are, the lock held.
		Math::Mat4 calculateLocalTransform() const;

		bool mDirty = true;

		Math::Quaternion<float> mRotateQuaternion;
		Math::Mat4 mTransform = Math::Mat4{ 1.f };

		Math::Vec3 mPos = {0.f};
		Math::Vec3 mScale = { 1.f };
		Math::Vec3 mRotate = { 0.f };
	};

	struct TransformMatComp {
		Math::Mat4 mTransform = Math::Mat4{ 1.f };
	};

}

using SFE::ComponentsModule::TransformComponent;
//using SFE::ComponentsModule::DirtyTransform;