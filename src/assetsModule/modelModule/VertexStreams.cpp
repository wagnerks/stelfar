#include "assetsModule/modelModule/VertexStreams.h"

#include <algorithm>
#include <cmath>

namespace SFE::VertexStreams {
	namespace {
		// A direction at unit length in signed 16-bit parts; one of no length stays none.
		void direction(const Math::Vec3& v, int16_t out[4]) {
			const float length = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
			const float scale = length > 1e-12f ? 32767.f / length : 0.f;
			const float parts[3] = { v.x, v.y, v.z };
			for (int i = 0; i < 3; ++i) {
				out[i] = static_cast<int16_t>(std::lround(std::clamp(parts[i] * scale, -32767.f, 32767.f)));
			}
			out[3] = 0;
		}
	}

	uint32_t limbOf(const Vertex3D& vertex) {
		return vertex.color.w > 1.5f && vertex.color.x >= 1.f ? static_cast<uint32_t>(vertex.color.x + 0.5f) : 0u;
	}

	void pack(const Vertex3D* from, const size_t count, Place* place, Surface* surface, Skin* skin) {
		for (size_t i = 0; i < count; ++i) {
			const Vertex3D& v = from[i];
			Place& p = place[i];
			p.position[0] = v.position.x;
			p.position[1] = v.position.y;
			p.position[2] = v.position.z;
			p.texCoords[0] = v.texCoords.x;
			p.texCoords[1] = v.texCoords.y;
			p.texCoords1[0] = v.texCoords1.x;
			p.texCoords1[1] = v.texCoords1.y;
			p.limb = limbOf(v);
			Surface& s = surface[i];
			direction(v.normal, s.normal);
			direction(v.tangent, s.tangent);
			direction(v.biTangent, s.biTangent);
			Skin& k = skin[i];
			for (int b = 0; b < MAX_BONE_INFLUENCE; ++b) {
				k.bones[b] = static_cast<int16_t>(std::clamp(v.boneIDs[b], -1, 32767));
				k.weights[b] = static_cast<uint16_t>(std::lround(std::clamp(v.weights[b], 0.f, 1.f) * 65535.f));
			}
		}
	}

	Render::VertexLayoutDesc layout() {
		using Render::VertexFormat;
		Render::VertexLayoutDesc desc;
		desc.bindings = {
			{ kPlace, sizeof(Place), Render::VertexInputRate::PerVertex },
			{ kSurface, sizeof(Surface), Render::VertexInputRate::PerVertex },
			{ kSkin, sizeof(Skin), Render::VertexInputRate::PerVertex },
		};
		desc.attributes = {
			{ 0, kPlace, VertexFormat::Float3, static_cast<uint32_t>(offsetof(Place, position)), false },
			{ 2, kPlace, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Place, texCoords)), false },
			{ 7, kPlace, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Place, texCoords1)), false },
			{ 8, kPlace, VertexFormat::UInt, static_cast<uint32_t>(offsetof(Place, limb)), false },
			{ 1, kSurface, VertexFormat::Short4Norm, static_cast<uint32_t>(offsetof(Surface, normal)), true },
			{ 3, kSurface, VertexFormat::Short4Norm, static_cast<uint32_t>(offsetof(Surface, tangent)), true },
			{ 4, kSurface, VertexFormat::Short4Norm, static_cast<uint32_t>(offsetof(Surface, biTangent)), true },
			{ 5, kSkin, VertexFormat::Short4, static_cast<uint32_t>(offsetof(Skin, bones)), false },
			{ 6, kSkin, VertexFormat::UShort4Norm, static_cast<uint32_t>(offsetof(Skin, weights)), true },
		};
		return desc;
	}
}
