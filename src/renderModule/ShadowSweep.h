#pragma once

#include <vector>

#include "assetsModule/modelModule/BoundingVolume.h"
#include "mathModule/Forward.h"

namespace SFE::Render {
	// The planes along `travel` (the way a light goes) through the edges of `frustum` the light grazes -- one face beside
	// the edge turned towards the light, the other away -- each facing in. With the frustum's faces turned up-light they
	// bound all the light can reach the frustum from, the frustum swept up-light: a caster wholly outside one of them casts
	// nowhere in it (GpuScene::cullShadowCasters).
	std::vector<FrustumModule::Plane> grazedPlanes(const FrustumModule::Frustum& frustum, const Math::Vec3& travel);
}
