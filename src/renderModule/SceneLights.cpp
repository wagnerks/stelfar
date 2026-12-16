#include "SceneLights.h"

#include <algorithm>
#include <cmath>

#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "mathModule/MatrixOperations.h"
#include "renderModule/Environment.h"
#include "systemsModule/systems/RenderSystem.h"

namespace SFE::Render {
	std::vector<DirectionalLight> gatherDirectionalLights(const float gain) {
		std::vector<DirectionalLight> lights;
		for (const auto& [id, light, transform] : ECSHandler::registry().view<const LightSourceComponent, const TransformComponent>()) {
			if (!light || !transform || light->getType() != ComponentsModule::eLightType::DIRECTIONAL) {
				continue;
			}
			const auto radiance = light->getLightColor() * (light->getIntensity() * gain);
			if (!(radiance.x > 0.f || radiance.y > 0.f || radiance.z > 0.f)) {
				continue;
			}
			const auto forward = Math::normalize(transform->getForward());
			lights.push_back({ forward * -1.f, radiance, transform->getRotate(), std::clamp(light->mShadowStrength, 0.f, 1.f),
				light->mWithShadows, id });
		}
		const auto luminance = [](const Math::Vec3& c) { return 0.2126f * c.x + 0.7152f * c.y + 0.0722f * c.z; };
		std::stable_sort(lights.begin(), lights.end(), [&](const auto& a, const auto& b) {
			return luminance(a.radiance) > luminance(b.radiance);
		});
		return lights;
	}

	SfeLightParams lightParams(const SystemsModule::RenderData& renderData) {
		SfeLightParams out{};
		// Unjittered, of the camera's turn and projection alone: what it gives back is a direction from the eye. With the
		// eye's place in it too, a thousand metres from the world's middle, the floats' rounding of its inverse turned the
		// direction another way by up to half a pixel each frame the eye moved: a background trembled as one walked.
		auto turned = renderData.current.view;
		turned[3][0] = turned[3][1] = turned[3][2] = 0.f;
		out.invViewProj = Math::inverse(renderData.current.projection * turned);
		if (!renderData.directional.empty()) {
			const auto& key = renderData.directional.front();
			out.toKey[0] = key.toLight.x;
			out.toKey[1] = key.toLight.y;
			out.toKey[2] = key.toLight.z;
			out.toKey[3] = 1.f;
			out.keyRadiance[0] = key.radiance.x;
			out.keyRadiance[1] = key.radiance.y;
			out.keyRadiance[2] = key.radiance.z;
		}
		out.keyRadiance[3] = renderData.current.wind.w;
		out.eye[0] = renderData.mCameraPos.x;
		out.eye[1] = renderData.mCameraPos.y;
		out.eye[2] = renderData.mCameraPos.z;
		if (const auto map = Environment::map(); map.texture) {
			const auto ambient = map.upperMean * renderData.graphics.sunIntensity;
			out.eye[3] = 1.f;
			out.ambient[0] = ambient.x;
			out.ambient[1] = ambient.y;
			out.ambient[2] = ambient.z;
		}
		return out;
	}
}
