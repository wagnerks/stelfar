#include "assetsModule/modelModule/VertexStreams.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

namespace SFE::VertexStreams {
	namespace {
		// A direction folded onto an octahedron, its first part in the low 16 bits, its second over them in `bits`, each
		// signed; one of no length kNoDirection.
		uint32_t folded(const Math::Vec3& v, const int bits) {
			const float sum = std::fabs(v.x) + std::fabs(v.y) + std::fabs(v.z);
			if (!(sum > 1e-12f)) {
				return kNoDirection;
			}
			float x = v.x / sum;
			float y = v.y / sum;
			if (v.z < 0.f) {
				const float turned = (1.f - std::fabs(y)) * (x >= 0.f ? 1.f : -1.f);
				y = (1.f - std::fabs(x)) * (y >= 0.f ? 1.f : -1.f);
				x = turned;
			}
			const auto part = [](const float value, const int in) {
				const auto most = static_cast<float>((1 << (in - 1)) - 1);
				return static_cast<uint32_t>(std::lround(std::clamp(value, -1.f, 1.f) * most)) & ((1u << in) - 1u);
			};
			return part(x, 16) | part(y, bits) << 16;
		}
	}

	uint32_t limbOf(const Vertex3D& vertex) {
		return vertex.color.w > 1.5f && vertex.color.x >= 1.f ? static_cast<uint32_t>(vertex.color.x + 0.5f) : 0u;
	}

	Skin skinOf(const Vertex3D& vertex) {
		Skin skin;
		for (int b = 0; b < MAX_BONE_INFLUENCE; ++b) {
			skin.bones[b] = static_cast<int16_t>(std::clamp(vertex.boneIDs[b], -1, 32767));
			skin.weights[b] = static_cast<uint16_t>(std::lround(std::clamp(vertex.weights[b], 0.f, 1.f) * 65535.f));
		}
		return skin;
	}

	size_t SkinList::Hash::operator()(const Skin& skin) const {
		uint64_t words[2];
		std::memcpy(words, &skin, sizeof(words));
		uint64_t h = words[0] * 0x9E3779B97F4A7C15ull ^ words[1];
		h ^= h >> 32;
		h *= 0xD6E8FEB86659FD93ull;
		return static_cast<size_t>(h ^ h >> 32);
	}

	void SkinList::add(const Vertex3D* vertices, const size_t count) {
		std::unique_lock lock(mMutex);
		for (size_t i = 0; i < count; ++i) {
			if (!onBones(vertices[i])) {
				continue;
			}
			const Skin skin = skinOf(vertices[i]);
			if (mPlaces.try_emplace(skin, static_cast<uint32_t>(mAll.size())).second) {
				mAll.push_back(skin);
			}
		}
	}

	uint32_t SkinList::hangsOf(const Vertex3D& vertex) const {
		std::shared_lock lock(mMutex);
		const auto found = mPlaces.find(skinOf(vertex));
		return found != mPlaces.end() ? kOnBones | found->second : 0u;
	}

	void pack(const Vertex3D* from, const size_t count, const SkinList& skins, Place* place, Surface* surface) {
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
			p.hangs = onBones(v) ? skins.hangsOf(v) : limbOf(v);
			Surface& s = surface[i];
			s.normal = folded(v.normal, 16);
			s.tangent = folded(v.tangent, 15);
			if (Math::dot(Math::cross(v.normal, v.tangent), v.biTangent) < 0.f) {
				s.tangent |= 1u << 31;
			}
		}
	}

	Render::VertexLayoutDesc layout() {
		using Render::VertexFormat;
		Render::VertexLayoutDesc desc;
		desc.bindings = {
			{ kPlace, sizeof(Place), Render::VertexInputRate::PerVertex },
			{ kSurface, sizeof(Surface), Render::VertexInputRate::PerVertex },
		};
		desc.attributes = {
			{ 0, kPlace, VertexFormat::Float3, static_cast<uint32_t>(offsetof(Place, position)), false },
			{ 2, kPlace, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Place, texCoords)), false },
			{ 7, kPlace, VertexFormat::Float2, static_cast<uint32_t>(offsetof(Place, texCoords1)), false },
			{ 8, kPlace, VertexFormat::UInt, static_cast<uint32_t>(offsetof(Place, hangs)), false },
			{ 1, kSurface, VertexFormat::UInt2, static_cast<uint32_t>(offsetof(Surface, normal)), false },
		};
		return desc;
	}
}
