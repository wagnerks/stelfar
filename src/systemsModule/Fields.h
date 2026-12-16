#pragma once

#include "componentsModule/FieldComponent.h"
#include "mathModule/Forward.h"

// The fields of the world at a point (docs/primitives.md, Fields): every FieldComponent of a role, added up. On the
// device's thread, recording a frame (WorldGuard), the fields as the frame took them (takeFrame).
namespace SFE::Fields {
	using Role = ComponentsModule::FieldComponent::Role;

	// With `withSettings` the settings' wind (GraphicsSettings::windStrength) takes the place of each wind's strength,
	// when they set one.
	Math::Vec3 at(Role role, const Math::Vec3& point, bool withSettings = true);
	// Whether the world has any field of the role.
	bool any(Role role);
	// Against the gravity at `point`, unit; +Y where there is none.
	Math::Vec3 up(const Math::Vec3& point);
	// The wind at `point` along the level there (across `up`): its direction, unit (+X in still air), and its size.
	struct Level {
		Math::Vec3 direction{ 1.f, 0.f, 0.f };
		float strength = 0.f;
	};
	Level levelWind(const Math::Vec3& point, bool withSettings = true);
	// The fields as the frame being recorded reads them: RenderSystem, on the main thread, as it publishes the frame.
	void takeFrame();
}
