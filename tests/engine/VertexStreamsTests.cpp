#include <gtest/gtest.h>

#include <cmath>
#include <random>
#include <set>

#include "assetsModule/modelModule/VertexStreams.h"

// A mesh's vertices as the GPU keeps them, in three streams (VertexStreams): what each pass reads, read back as the GPU
// reads it.
namespace SFE::VertexStreamsTests {
	float unpack(int16_t part) {
		return (std::max)(static_cast<float>(part) / 32767.f, -1.f);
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
			v.tangent = d;
			v.biTangent = { -d.x, -d.y, -d.z };
			VertexStreams::Place place{};
			VertexStreams::Surface surface{};
			VertexStreams::Skin skin{};
			VertexStreams::pack(&v, 1, &place, &surface, &skin);
			for (const auto& [parts, sign] : { std::pair{ surface.normal, 1.f }, std::pair{ surface.tangent, 1.f }, std::pair{ surface.biTangent, -1.f } }) {
				const Math::Vec3 back{ unpack(parts[0]), unpack(parts[1]), unpack(parts[2]) };
				const float backLength = std::sqrt(back.x * back.x + back.y * back.y + back.z * back.z);
				// The angle between them by its sine, which floats keep where a cosine this near 1 rounds to it.
				const Math::Vec3 c{ back.y * d.z - back.z * d.y, back.z * d.x - back.x * d.z, back.x * d.y - back.y * d.x };
				const float sine = std::sqrt(c.x * c.x + c.y * c.y + c.z * c.z) / backLength;
				EXPECT_GT(sign * (back.x * d.x + back.y * d.y + back.z * d.z), 0.f);
				EXPECT_LT(std::asin((std::min)(sine, 1.f)), 0.01f * 3.14159265f / 180.f);
				EXPECT_NEAR(backLength, 1.f, 1e-4f);
			}
		}
		// None stays none: a mesh with no tangents shades without a normal map (sfe_gbuffer_vertex.glsl).
		Vertex3D flat = vertex();
		flat.tangent = { 0.f, 0.f, 0.f };
		VertexStreams::Place place{};
		VertexStreams::Surface surface{};
		VertexStreams::Skin skin{};
		VertexStreams::pack(&flat, 1, &place, &surface, &skin);
		EXPECT_EQ(surface.tangent[0], 0);
		EXPECT_EQ(surface.tangent[1], 0);
		EXPECT_EQ(surface.tangent[2], 0);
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
			case Render::VertexFormat::Short4Norm:
			case Render::VertexFormat::UShort4Norm:
			case Render::VertexFormat::Short4: size = 8; break;
			default: ADD_FAILURE() << "a format the streams do not use"; break;
			}
			EXPECT_LE(a.offset + size, layout.bindings[a.binding].stride) << a.location;
		}
		EXPECT_EQ(locations, (std::set<uint32_t>{ 0, 1, 2, 3, 4, 5, 6, 7, 8 }));
		// What a shadow or a depth reads is the first stream alone, one 32-byte read a vertex.
		EXPECT_EQ(layout.bindings[VertexStreams::kPlace].stride, 32u);
	}
}
