#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <set>
#include <tuple>

#include "assetsModule/modelModule/VertexStreams.h"

// A mesh's vertices as the GPU keeps them, in three streams (VertexStreams): what each pass reads, read back as the GPU
// reads it.
namespace SFE::VertexStreamsTests {
	// A direction as sfe_vertex_surface.glsl opens it.
	Math::Vec3 unfolded(const uint32_t word, const int bits) {
		const auto part = [&](const uint32_t from, const int in) { return static_cast<int32_t>(from << (32 - in)) >> (32 - in); };
		const int32_t x = part(word & 0xFFFFu, 16);
		if (x == -32768) {
			return { 0.f, 0.f, 0.f };
		}
		Math::Vec3 n{ static_cast<float>(x) / 32767.f, static_cast<float>(part(word >> 16, bits)) / static_cast<float>((1 << (bits - 1)) - 1), 0.f };
		n.z = 1.f - std::fabs(n.x) - std::fabs(n.y);
		const float under = (std::max)(-n.z, 0.f);
		n.x += n.x >= 0.f ? -under : under;
		n.y += n.y >= 0.f ? -under : under;
		return Math::normalize(n);
	}

	Math::Vec3 biTangentOf(const VertexStreams::Surface& surface) {
		return Math::cross(unfolded(surface.normal, 16), unfolded(surface.tangent, 15)) * (surface.tangent >> 31 ? -1.f : 1.f);
	}

	Vertex3D vertex() {
		Vertex3D v;
		v.position = { 1.25f, -3.5f, 1024.125f };
		v.texCoords = { 0.3f, 17.75f };
		v.texCoords1 = { -2.f, 0.001f };
		v.normal = { 0.f, 1.f, 0.f };
		v.tangent = { 1.f, 0.f, 0.f };
		v.biTangent = { 0.f, 0.f, -1.f };
		v.color = { 1.f, 1.f, 1.f, 1.f };
		return v;
	}

	TEST(VertexStreams, WhereItIsAndWhatIsCutOutAreKeptExactly) {
		const Vertex3D v = vertex();
		VertexStreams::Place place{};
		VertexStreams::Surface surface{};
		VertexStreams::Skin skin{};
		VertexStreams::pack(&v, 1, &place, &surface, &skin);
		EXPECT_EQ(place.position[0], v.position.x);
		EXPECT_EQ(place.position[1], v.position.y);
		EXPECT_EQ(place.position[2], v.position.z);
		EXPECT_EQ(place.texCoords[0], v.texCoords.x);
		EXPECT_EQ(place.texCoords[1], v.texCoords.y);
		EXPECT_EQ(place.texCoords1[0], v.texCoords1.x);
		EXPECT_EQ(place.texCoords1[1], v.texCoords1.y);
	}

	TEST(VertexStreams, TheLimbIsTheColoursMarkAndNoColourElse) {
		Vertex3D v = vertex();
		EXPECT_EQ(VertexStreams::limbOf(v), 0u); // white
		v.color = { 37.f, 0.f, 0.f, 2.f };
		EXPECT_EQ(VertexStreams::limbOf(v), 37u);
		v.color = { 0.5f, 0.f, 0.f, 2.f }; // no limb has place 0
		EXPECT_EQ(VertexStreams::limbOf(v), 0u);
		v.color = { 120000.f, 0.f, 0.f, 2.f };
		VertexStreams::Place place{};
		VertexStreams::Surface surface{};
		VertexStreams::Skin skin{};
		VertexStreams::pack(&v, 1, &place, &surface, &skin);
		EXPECT_EQ(place.limb, 120000u);
	}

	TEST(VertexStreams, DirectionsComeBackToAHundredthOfADegree) {
		std::mt19937 random(11);
		std::uniform_real_distribution<float> part(-1.f, 1.f);
		std::uniform_real_distribution<float> length(0.2f, 4.f);
		for (int i = 0; i < 5000; ++i) {
			Vertex3D v = vertex();
			Math::Vec3 d{ part(random), part(random), part(random) };
			const float l = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
			if (l < 1e-3f) {
				continue;
			}
			d = { d.x / l, d.y / l, d.z / l };
			const float stretch = length(random);
			v.normal = { d.x * stretch, d.y * stretch, d.z * stretch };
			// A tangent square to it, and a bitangent on either side of the two.
			const Math::Vec3 off = std::fabs(d.y) < 0.9f ? Math::Vec3{ 0.f, 1.f, 0.f } : Math::Vec3{ 1.f, 0.f, 0.f };
			v.tangent = Math::normalize(Math::cross(off, d));
			v.biTangent = Math::cross(d, v.tangent) * (i % 2 ? 1.f : -1.f);
			VertexStreams::Place place{};
			VertexStreams::Surface surface{};
			VertexStreams::Skin skin{};
			VertexStreams::pack(&v, 1, &place, &surface, &skin);
			for (const auto& [back, was, within] : { std::tuple{ unfolded(surface.normal, 16), d, 0.01f },
					std::tuple{ unfolded(surface.tangent, 15), v.tangent, 0.01f }, std::tuple{ biTangentOf(surface), v.biTangent, 0.02f } }) {
				// The angle between them by its sine, which floats keep where a cosine this near 1 rounds to it.
				EXPECT_GT(Math::dot(back, was), 0.f);
				EXPECT_LT(std::asin((std::min)(Math::length(Math::cross(back, was)), 1.f)), within * 3.14159265f / 180.f);
			}
		}
		// Straight along the axes, either way: exactly, and never taken for none.
		for (int axis = 0; axis < 3; ++axis) {
			for (const float way : { 1.f, -1.f }) {
				Vertex3D v = vertex();
				v.normal = v.tangent = { axis == 0 ? way : 0.f, axis == 1 ? way : 0.f, axis == 2 ? way : 0.f };
				VertexStreams::Place place{};
				VertexStreams::Surface surface{};
				VertexStreams::Skin skin{};
				VertexStreams::pack(&v, 1, &place, &surface, &skin);
				EXPECT_NEAR(Math::dot(unfolded(surface.normal, 16), v.normal), 1.f, 1e-6f);
				EXPECT_NEAR(Math::dot(unfolded(surface.tangent, 15), v.normal), 1.f, 1e-6f);
			}
		}
		// None stays none: a mesh with no tangents shades without a normal map (sfe_gbuffer_vertex.glsl).
		Vertex3D flat = vertex();
		flat.tangent = { 0.f, 0.f, 0.f };
		VertexStreams::Place place{};
		VertexStreams::Surface surface{};
		VertexStreams::Skin skin{};
		VertexStreams::pack(&flat, 1, &place, &surface, &skin);
		EXPECT_EQ(Math::length(unfolded(surface.tangent, 15)), 0.f);
		EXPECT_EQ(Math::length(biTangentOf(surface)), 0.f);
	}

	TEST(VertexStreams, BonesExactlyAndWeightsToA65535th) {
		Vertex3D v = vertex();
		v.boneIDs[0] = 0;
		v.boneIDs[1] = 211;
		v.boneIDs[2] = -1;
		v.boneIDs[3] = -1;
		v.weights[0] = 0.6f;
		v.weights[1] = 0.4f;
		v.weights[2] = 0.f;
		v.weights[3] = 0.f;
		VertexStreams::Place place{};
		VertexStreams::Surface surface{};
		VertexStreams::Skin skin{};
		VertexStreams::pack(&v, 1, &place, &surface, &skin);
		for (int b = 0; b < 4; ++b) {
			EXPECT_EQ(skin.bones[b], v.boneIDs[b]);
			EXPECT_NEAR(skin.weights[b] / 65535.f, v.weights[b], 0.5f / 65535.f + 1e-7f);
		}
	}

	TEST(VertexStreams, EachLocationOnceInsideItsStreamsStride) {
		const auto layout = VertexStreams::layout();
		ASSERT_EQ(layout.bindings.size(), static_cast<size_t>(VertexStreams::kCount));
		std::set<uint32_t> locations;
		for (const auto& a : layout.attributes) {
			EXPECT_TRUE(locations.insert(a.location).second) << a.location;
			ASSERT_LT(a.binding, layout.bindings.size());
			uint32_t size = 0;
			switch (a.format) {
			case Render::VertexFormat::Float2: size = 8; break;
			case Render::VertexFormat::Float3: size = 12; break;
			case Render::VertexFormat::UInt: size = 4; break;
			case Render::VertexFormat::UInt2:
			case Render::VertexFormat::UShort4Norm:
			case Render::VertexFormat::Short4: size = 8; break;
			default: ADD_FAILURE() << "a format the streams do not use"; break;
			}
			EXPECT_LE(a.offset + size, layout.bindings[a.binding].stride) << a.location;
		}
		EXPECT_EQ(locations, (std::set<uint32_t>{ 0, 1, 2, 5, 6, 7, 8 }));
		// What a shadow or a depth reads is the first stream alone, one 32-byte read a vertex.
		EXPECT_EQ(layout.bindings[VertexStreams::kPlace].stride, 32u);
	}
}
