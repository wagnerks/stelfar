#include "renderModule/Media.h"

#include <algorithm>

#include "componentsModule/MediumComponent.h"
#include "componentsModule/TransformComponent.h"
#include "core/ECSHandler.h"
#include "mathModule/MatrixOperations.h"
#include "mathModule/VectorOperations.h"

namespace SFE::Render::Media {
	namespace {
		auto volumes() {
			return ECSHandler::registry().view<const ComponentsModule::MediumComponent, const ComponentsModule::TransformComponent>();
		}

		bool lit(const ComponentsModule::MediumComponent& medium) {
			return medium.density > 0.f && (medium.scattering > 0.f || medium.absorption > 0.f);
		}

		SfeMedium gpuMedium(const ComponentsModule::MediumComponent& m, const Math::Mat4& transform) {
			SfeMedium g{};
			const auto origin = Math::Vec3{ transform[3][0], transform[3][1], transform[3][2] };
			const auto axis = Math::normalize(Math::Vec3{ transform[1][0], transform[1][1], transform[1][2] });
			const auto toLocal = Math::inverseAffine(transform);
			const float shape = m.shape == ComponentsModule::MediumComponent::Shape::Shell ? 1.f
				: m.shape == ComponentsModule::MediumComponent::Shape::Box ? 2.f : 0.f;
			const float radius = (std::max)(m.radius, 0.f);
			g = {
				{ origin.x, origin.y, origin.z, radius },
				{ std::clamp(m.innerRadius, 0.f, radius), (std::max)(0.f, m.scaleHeight),
					m.density * (std::max)(0.f, m.scattering), m.density * (std::max)(0.f, m.absorption) },
				{ m.color.x, m.color.y, m.color.z, std::clamp(m.anisotropy, -0.95f, 0.95f) },
				{ axis.x, axis.y, axis.z, shape },
				{ m.noiseVelocity.x, m.noiseVelocity.y, m.noiseVelocity.z, std::clamp(m.noiseStrength, 0.f, 1.f) },
				{ (std::max)(m.noiseScale, 0.f), 0.f, 0.f, 0.f },
			};
			for (int row = 0; row < 3; ++row) {
				for (int column = 0; column < 4; ++column) {
					g.toLocal[row][column] = toLocal[column][row];
				}
			}
			return g;
		}
	}

	bool any() {
		for (const auto& [id, medium, transform] : volumes()) {
			if (medium && transform && lit(*medium)) {
				return true;
			}
		}
		return false;
	}

	std::vector<SfeMedium> gather() {
		std::vector<SfeMedium> media;
		for (const auto& [id, medium, transform] : volumes()) {
			if (media.size() < static_cast<size_t>(kSfeMedia) && medium && transform && lit(*medium)) {
				media.push_back(gpuMedium(*medium, transform->getTransform()));
			}
		}
		return media;
	}
}
