#include "SceneLights.h"

#include <algorithm>
#include <cmath>

#include "componentsModule/LightSourceComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "core/Engine.h"
#include "renderModule/FrameBlackboard.h"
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
		// The key the brightest that casts shadows: a flash brighter than the moon lights beside it, not as it.
		if (const auto key = std::find_if(lights.begin(), lights.end(), [](const auto& light) { return light.castsShadows; });
			key != lights.end()) {
			std::rotate(lights.begin(), key, key + 1);
		}
		return lights;
	}

	int sceneLights(const SystemsModule::RenderData& renderData, SfePointLight (&out)[kSfePointLights]) {
		int count = 0;
		if (const auto* point = renderData.frame.data<PointShadowFrame>(FrameId::PointShadow)) {
			for (const auto& lit : point->lights) {
				if (count >= kSfePointLights) {
					break;
				}
				auto& light = out[count++];
				light = {};
				light.Position = lit.position;
				light.texelSize = lit.texelSize;
				light.bias = lit.bias;
				light.samples = lit.samples;
				light.radius = lit.radius;
				light.size = lit.size;
				light.offset = lit.firstFace;
				light.Layers = lit.faces;
				light.Type = lit.spot ? 1 : 0;
				light.Direction = lit.direction;
				light.cosInner = lit.cosInner;
				light.cosOuter = lit.cosOuter;
				light.Color = lit.color;
				light.Linear = lit.linear;
				light.Quadratic = lit.quadratic;
			}
		}
		// The directional lights past the key one, which the cascades are cast from: along Direction from afar, in no
		// shadow. No reach: what loops over the lamps passes them over.
		for (size_t i = 1; i < renderData.directional.size() && count < kSfePointLights; ++i) {
			const auto& lit = renderData.directional[i];
			auto& light = out[count++];
			light = {};
			light.Type = 2;
			light.radius = 1e-6f;
			light.Position = { 0.f, -1e9f, 0.f };
			light.Direction = lit.toLight * -1.f;
			light.Color = lit.radiance;
		}
		return count;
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
