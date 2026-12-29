#include <cmath>
#include <filesystem>
#include <regex>
#include <string>
#include <system_error>
#include <vector>

#include <gtest/gtest.h>

#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
#include "core/FileSystem.h"
#include "renderModule/LodRule.h"

// Whether a mesh's back side is never seen (markOneSided), as GeometryPass and the game's litter then cull its back
// faces: a closed surface facing out is, however its corners are split; a rigid one with a thin open tube on it, as a
// bucket with its handle's wire, is too; a sheet, an open box, one facing in, or the tubed one skinned are not.
namespace SFE::MeshLodTests {
	struct Builder {
		Mesh<Vertex3D> mesh;

		unsigned add(const float x, const float y, const float z) {
			Vertex3D v;
			v.position = { x, y, z };
			mesh.vertices.edit().push_back(v);
			return static_cast<unsigned>(mesh.vertices.size() - 1);
		}
		void triangle(const unsigned a, const unsigned b, const unsigned c) { mesh.indices.insert(mesh.indices.end(), { a, b, c }); }
		// Counter-clockwise seen from where its front faces.
		void quad(const unsigned a, const unsigned b, const unsigned c, const unsigned d) {
			triangle(a, b, c);
			triangle(a, c, d);
		}
	};

	// A unit cube about `at`, its faces facing out; each face its own four corners when `split`, as an exporter leaves
	// them at sharp edges. `top` false leaves the top open.
	void cube(Builder& b, const float at[3], const bool split, const bool top = true) {
		const float h = 0.5f;
		unsigned shared[8];
		for (int i = 0; i < 8; ++i) {
			shared[i] = split ? 0 : b.add(at[0] + (i & 1 ? h : -h), at[1] + (i & 2 ? h : -h), at[2] + (i & 4 ? h : -h));
		}
		// Each face's corners, counter-clockwise from outside: bit 0 x, bit 1 y, bit 2 z.
		const int faces[6][4] = { { 1, 3, 7, 5 }, { 0, 4, 6, 2 }, { 2, 6, 7, 3 }, { 0, 1, 5, 4 }, { 4, 5, 7, 6 }, { 0, 2, 3, 1 } };
		for (int f = 0; f < 6; ++f) {
			if (!top && f == 2) {
				continue;
			}
			unsigned corner[4];
			for (int k = 0; k < 4; ++k) {
				const int i = faces[f][k];
				corner[k] = split ? b.add(at[0] + (i & 1 ? h : -h), at[1] + (i & 2 ? h : -h), at[2] + (i & 4 ? h : -h)) : shared[i];
			}
			b.quad(corner[0], corner[1], corner[2], corner[3]);
		}
	}

	// A thin tube along x from `from`, open at both ends, its outside facing out.
	void tube(Builder& b, const float from[3], const float length, const float radius) {
		constexpr int kSides = 8;
		unsigned ring[2][kSides];
		for (int end = 0; end < 2; ++end) {
			for (int s = 0; s < kSides; ++s) {
				const float angle = 2.f * 3.14159265f * static_cast<float>(s) / kSides;
				ring[end][s] = b.add(from[0] + length * static_cast<float>(end), from[1] + radius * std::cos(angle), from[2] + radius * std::sin(angle));
			}
		}
		for (int s = 0; s < kSides; ++s) {
			const int t = (s + 1) % kSides;
			b.quad(ring[0][s], ring[0][t], ring[1][t], ring[1][s]);
		}
	}

	void reverse(Mesh<Vertex3D>& mesh) {
		for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) {
			std::swap(mesh.indices[i + 1], mesh.indices[i + 2]);
		}
	}

	constexpr float kOrigin[3] = { 0.f, 0.f, 0.f };

	TEST(MeshLod, AClosedSurfaceFacingOutIsOneSided) {
		Builder shared;
		cube(shared, kOrigin, false);
		markOneSided(shared.mesh);
		EXPECT_TRUE(shared.mesh.oneSided);

		Builder split;
		cube(split, kOrigin, true);
		markOneSided(split.mesh);
		EXPECT_TRUE(split.mesh.oneSided);
	}

	TEST(MeshLod, ASurfaceFacingInIsNot) {
		Builder b;
		cube(b, kOrigin, true);
		reverse(b.mesh);
		markOneSided(b.mesh);
		EXPECT_FALSE(b.mesh.oneSided);
	}

	TEST(MeshLod, ASheetIsNot) {
		Builder b;
		b.quad(b.add(-0.5f, 0.f, -0.5f), b.add(-0.5f, 0.f, 0.5f), b.add(0.5f, 0.f, 0.5f), b.add(0.5f, 0.f, -0.5f));
		markOneSided(b.mesh);
		EXPECT_FALSE(b.mesh.oneSided);
	}

	TEST(MeshLod, AnOpenBoxIsNot) {
		Builder b;
		cube(b, kOrigin, true, false);
		markOneSided(b.mesh);
		EXPECT_FALSE(b.mesh.oneSided);
	}

	TEST(MeshLod, AClosedSurfaceWithAThinOpenTubeIsOneSidedWhileRigid) {
		Builder b;
		cube(b, kOrigin, true);
		const float handle[3] = { -0.4f, 0.7f, 0.f };
		tube(b, handle, 0.8f, 0.01f);
		markOneSided(b.mesh);
		EXPECT_TRUE(b.mesh.oneSided);

		for (auto& v : b.mesh.vertices.edit()) {
			v.boneIDs[0] = 0;
			v.weights[0] = 1.f;
		}
		markOneSided(b.mesh);
		EXPECT_FALSE(b.mesh.oneSided);
	}

	// Which level of a chain is drawn (shaders/sfe_lod.glsl, the scene's culls' and through LodRule.h a pass's of its own
	// instances): the coarsest whose error is within the allowed share of the mesh's extent, and that share growing with
	// the distance and the bias, never finer than a shadow map's texels show.
	constexpr float kErrors[kSfeMeshLodErrors] = { 0.01f, 0.02f, 0.04f, 0.08f, 0.16f, 0.32f };

	constexpr float kNoneLost[kSfeMeshLodErrors] = {};

	TEST(LodRule, TheCoarsestLevelWithinTheAllowedError) {
		using Render::LodRule::sfeLodLevel;
		EXPECT_EQ(sfeLodLevel(kErrors, kNoneLost, 7u, 0.005f, 0.f), 0u) << "under every level's error";
		EXPECT_EQ(sfeLodLevel(kErrors, kNoneLost, 7u, 0.02f, 0.f), 2u) << "an error equal to the allowed one is within it";
		EXPECT_EQ(sfeLodLevel(kErrors, kNoneLost, 7u, 1.f, 0.f), 6u);
		EXPECT_EQ(sfeLodLevel(kErrors, kNoneLost, 3u, 1.f, 0.f), 2u) << "past the end of a shorter chain";
		EXPECT_EQ(sfeLodLevel(kErrors, kNoneLost, 1u, 1.f, 0.f), 0u) << "a mesh with no coarser level";
	}

	// A level that has lost a piece is drawn only once that piece is within its own allowance, however little it strays:
	// a twig gone is a stroke less, not an edge moved.
	TEST(LodRule, ALevelThatLostAPieceWaitsForItsOwnAllowance) {
		using Render::LodRule::sfeLodLevel;
		constexpr float kLost[kSfeMeshLodErrors] = { 0.f, 0.f, 0.005f, 0.01f, 0.02f, 0.04f };
		EXPECT_EQ(sfeLodLevel(kErrors, kLost, 7u, 1.f, 0.f), 2u) << "the levels that lost nothing";
		EXPECT_EQ(sfeLodLevel(kErrors, kLost, 7u, 1.f, 0.01f), 4u);
		EXPECT_EQ(sfeLodLevel(kErrors, kLost, 7u, 0.04f, 1.f), 3u) << "and still within the allowed error";
	}

	// The pixels a unit covers a unit away are a screen's 1080 lines', whatever the frame's: a level is picked by how big a
	// mesh looks, the same at 4K and at any render scale.
	TEST(LodRule, PixelsAreThoseOfAScreen1080LinesHigh) {
		using Render::LodRule::sfeLodPixelsPerUnit;
		EXPECT_FLOAT_EQ(sfeLodPixelsPerUnit(1.f), 540.f) << "at 90 degrees up and down, half the lines a unit away";
		EXPECT_FLOAT_EQ(sfeLodPixelsPerUnit(2.f), 2.f * sfeLodPixelsPerUnit(1.f)) << "a narrower view, more pixels";
	}

	TEST(LodRule, AllowedGrowsWithDistanceAndDoublesPerBias) {
		using Render::LodRule::sfeLodAllowed;
		constexpr float kPixels = 2.f;
		constexpr float kPerUnit = 1000.f;
		// 2 pixels of a mesh 1 m across seen from 10 m, 100 pixels: a share of 0.02.
		const float atTen = sfeLodAllowed(kPixels, 0u, 0.5f, kPerUnit, 10.f, 0.f);
		EXPECT_FLOAT_EQ(atTen, 0.02f);
		EXPECT_FLOAT_EQ(sfeLodAllowed(kPixels, 0u, 0.5f, kPerUnit, 20.f, 0.f), 2.f * atTen) << "twice as far, twice the share";
		EXPECT_FLOAT_EQ(sfeLodAllowed(kPixels, 1u, 0.5f, kPerUnit, 10.f, 0.f), 2.f * atTen) << "a step of bias doubles the pixels";
		EXPECT_FLOAT_EQ(sfeLodAllowed(kPixels, 0u, 1.f, kPerUnit, 10.f, 0.f), 0.5f * atTen) << "twice the size, half the share";
		// A cascade of a texel a metre shows the mesh 1 texel across, coarser than its 100 pixels; one of 1e5 a metre
		// finer, which leaves the pixels' share.
		EXPECT_FLOAT_EQ(sfeLodAllowed(kPixels, 0u, 0.5f, kPerUnit, 10.f, 1.f), 2.f) << "finer than the map's texels show";
		EXPECT_FLOAT_EQ(sfeLodAllowed(kPixels, 0u, 0.5f, kPerUnit, 10.f, 1e5f), atTen);
		const float atTheEye = sfeLodAllowed(kPixels, 0u, 0.5f, kPerUnit, 0.f, 0.f);
		EXPECT_TRUE(std::isfinite(atTheEye)) << "a distance of 0 divides by 0";
		EXPECT_GT(atTheEye, 0.f);
		EXPECT_LT(atTheEye, atTen);
	}

	// One number says what may change on a thing of any size: on a small one that many pixels, on a large one more, as the root
	// of how large it shows; and a larger error is never noticed less, or a level would hide a better one behind it.
	TEST(NoticedError, IsWeighedByTheThingItChanges) {
		EXPECT_FLOAT_EQ(noticedError(0.01f, 0.1f), 0.01f) << "a tenth of a lamp is another lamp";
		EXPECT_FLOAT_EQ(noticedError(0.01f, 1.f), 0.005f) << "a hundredth of a wall half as much";
		EXPECT_FLOAT_EQ(noticedError(0.01f, 0.f), 0.01f) << "of what was not told it counts whole";
		// The most that may change against one pixel, by how many pixels large the thing is.
		const auto allowed = [](const float pixels) {
			float most = 0.f;
			for (float strays = 0.01f; noticedError(strays, pixels) <= 1.f; strays += 0.01f) {
				most = strays;
			}
			return most;
		};
		EXPECT_NEAR(allowed(40.f), 1.f, 0.02f);
		EXPECT_NEAR(allowed(200.f), 2.f, 0.02f);
		EXPECT_NEAR(allowed(800.f), 4.f, 0.02f);
		float last = 0.f;
		for (float strays = 0.f; strays < 0.2f; strays += 0.001f) {
			EXPECT_GE(noticedError(strays, 1.f), last);
			last = noticedError(strays, 1.f);
		}
	}

	// A mesh is as fine as its smallest piece -- two lamps, one of them small -- while its pieces are few; many are read
	// together, as a tree's leaves are.
	TEST(NoticedError, AMeshIsAsFineAsItsSmallestPieceWhileTheyAreFew) {
		const auto discs = [](const int count, const float least) {
			Builder b;
			for (int d = 0; d < count; ++d) {
				const float x = static_cast<float>(d) / static_cast<float>(count - 1), radius = d ? 0.02f : 0.5f * least;
				constexpr int kSides = 64;
				const unsigned middle = b.add(x, 0.f, 0.f);
				std::vector<unsigned> rim;
				for (int k = 0; k < kSides; ++k) {
					const float a = 6.2831853f * static_cast<float>(k) / kSides;
					rim.push_back(b.add(x + radius * std::cos(a), radius * std::sin(a), 0.f));
				}
				for (int k = 0; k < kSides; ++k) {
					b.triangle(middle, rim[k], rim[(k + 1) % kSides]);
				}
			}
			weldMesh(b.mesh);
			buildMeshLods(b.mesh);
			return b.mesh;
		};
		const auto two = discs(2, 0.01f);
		ASSERT_FALSE(two.lodIndices.empty());
		EXPECT_NEAR(two.detail, 0.01f, 1e-3f);
		const auto many = discs(static_cast<int>(kLoosePiecesLeast) + 4, 0.01f);
		ASSERT_FALSE(many.lodIndices.empty());
		EXPECT_GT(many.detail, 1.f);
		const auto more = discs(static_cast<int>(kLoosePiecesLeast) * 4, 0.01f);
		EXPECT_GT(more.detail, many.detail) << "one leaf of more leaves is noticed less";
	}

	// A long thin thing is as large as it is thick: a pole a hundred times as long as it is thick that loses its roundness is
	// another shape, whatever share of its length that is; and a block keeps being weighed by its size.
	TEST(NoticedError, APoleIsWeighedByItsThickness) {
		const auto pole = [](const float length, const float radius, const Math::Vec3 way) {
			Builder b;
			constexpr int kSides = 16, kRings = 25;
			const auto x = Math::normalize(way);
			const auto y = Math::normalize(Math::cross(x, Math::Vec3{ 0.3f, 1.f, 0.2f }));
			const auto z = Math::cross(x, y);
			std::vector<unsigned> at;
			for (int r = 0; r < kRings; ++r) {
				for (int k = 0; k < kSides; ++k) {
					const float a = 6.2831853f * static_cast<float>(k) / kSides;
					const auto out = y * std::cos(a) + z * std::sin(a);
					const auto p = x * (length * static_cast<float>(r) / (kRings - 1)) + out * radius;
					at.push_back(b.add(p.x, p.y, p.z));
					b.mesh.vertices.edit().back().normal = out;
				}
			}
			for (int r = 0; r + 1 < kRings; ++r) {
				for (int k = 0; k < kSides; ++k) {
					const int n = (k + 1) % kSides;
					b.triangle(at[r * kSides + k], at[r * kSides + n], at[(r + 1) * kSides + n]);
					b.triangle(at[r * kSides + k], at[(r + 1) * kSides + n], at[(r + 1) * kSides + k]);
				}
			}
			weldMesh(b.mesh);
			buildMeshLods(b.mesh);
			return b.mesh;
		};
		const auto along = pole(7.5f, 0.05f, { 1.f, 0.f, 0.f });
		ASSERT_FALSE(along.lodIndices.empty());
		EXPECT_NEAR(along.detail, 0.1f / 7.5f, 2e-3f);
		// Lying aslant, its box as wide as it is long, it is the same pole: the extent is the box's longest side.
		const auto aslant = pole(7.5f, 0.05f, { 1.f, 1.f, 0.f });
		EXPECT_NEAR(aslant.detail, 0.1f / 5.3f, 3e-3f);
		const auto block = pole(0.1f, 0.05f, { 1.f, 0.f, 0.f });
		ASSERT_FALSE(block.lodIndices.empty());
		EXPECT_GT(block.detail, 0.9f);
	}

	// A mesh of loose cards (a tree's needle sprays) the simplifier cannot collapse within its error gets levels that drop
	// whole cards, the smallest first: each level fewer triangles than the one above, the cards it keeps the biggest, and
	// its error at least the biggest card it has dropped against the mesh's longest side. A card is its corners at one
	// place: its two triangles, each with a normal of its own, as an exporter leaves a card bent along its middle, go
	// together.
	TEST(MeshLod, LooseCardsAreDroppedSmallestFirst) {
		Builder b;
		constexpr int kCards = 64;
		const auto side = [](const int i) { return 0.05f + 0.01f * static_cast<float>(i); };
		for (int i = 0; i < kCards; ++i) {
			const float x = static_cast<float>(i);
			const float s = side(i);
			unsigned c[6] = { b.add(x, 0.f, 0.f), b.add(x + s, 0.f, 0.f), b.add(x + s, s, 0.f), b.add(x, 0.f, 0.f), b.add(x + s, s, 0.f), b.add(x, s, 0.f) };
			for (int k = 0; k < 6; ++k) {
				b.mesh.vertices.edit()[c[k]].normal = k < 3 ? Math::Vec3{ 0.f, 0.f, 1.f } : Math::Vec3{ 0.f, 0.6f, 0.8f };
			}
			b.triangle(c[0], c[1], c[2]);
			b.triangle(c[3], c[4], c[5]);
		}
		weldMesh(b.mesh);
		buildMeshLods(b.mesh, { .errorPerLevel = 0.001f });
		ASSERT_GE(b.mesh.lodIndices.size(), 2u) << "no levels for loose cards";
		ASSERT_EQ(b.mesh.lodIndices.size(), b.mesh.lodErrors.size());
		const float extent = static_cast<float>(kCards - 1) + side(kCards - 1);
		size_t above = b.mesh.indices.size();
		for (size_t k = 0; k < b.mesh.lodIndices.size(); ++k) {
			const auto& level = b.mesh.lodIndices[k];
			EXPECT_LT(level.size(), above) << "level " << k;
			above = level.size();
			std::vector<int> triangles(kCards, 0);
			for (size_t t = 0; t + 2 < level.size(); t += 3) {
				++triangles[static_cast<int>(b.mesh.vertices.read()[level[t]].position[0] + 1e-3f)];
			}
			int smallestKept = kCards;
			int biggestDropped = -1;
			for (int i = 0; i < kCards; ++i) {
				EXPECT_TRUE(triangles[i] == 0 || triangles[i] == 2) << "card " << i << " split at level " << k;
				if (triangles[i] > 0) {
					smallestKept = (std::min)(smallestKept, i);
				}
				else {
					biggestDropped = i;
				}
			}
			EXPECT_LT(biggestDropped, smallestKept) << "a card kept smaller than one dropped, level " << k;
			if (biggestDropped >= 0) {
				EXPECT_GE(b.mesh.lodErrors[k] + 1e-6f, side(biggestDropped) / extent) << "level " << k;
			}
			if (k > 0) {
				EXPECT_GE(b.mesh.lodErrors[k], b.mesh.lodErrors[k - 1]) << "level " << k;
			}
		}
		// A card about as long as it is wide is no stroke: a level without it has lost none (Mesh::lodLost).
		EXPECT_TRUE(b.mesh.lodLost.empty());
	}

	// A loose piece goes by the width of the stroke it leaves on the screen, its second side along its own axes, not by its
	// length: twigs a metre and a half long and four centimetres thick go before unit blocks, and a level that has dropped
	// twigs alone strays by their thickness. By length, the twigs, half again as long as a block, were the last to go.
	TEST(MeshLod, LoosePiecesGoByTheWidthOfTheirStroke) {
		Builder b;
		constexpr int kEach = 32;
		constexpr float kTwigRadius = 0.02f;
		for (int i = 0; i < kEach; ++i) {
			const float at[3] = { 2.f * static_cast<float>(i), 0.f, 0.f };
			tube(b, at, 1.5f, kTwigRadius);
		}
		for (int i = 0; i < kEach; ++i) {
			const float at[3] = { 2.f * static_cast<float>(i), 4.f, 0.f };
			cube(b, at, false);
		}
		weldMesh(b.mesh);
		// An error so small the simplifier can collapse nothing: the levels drop pieces from the start.
		buildMeshLods(b.mesh, { .errorPerLevel = 1e-5f });
		ASSERT_GE(b.mesh.lodIndices.size(), 2u) << "no levels for loose pieces";
		const float extent = 2.f * static_cast<float>(kEach - 1) + 1.5f;
		bool twigsAlone = false;
		for (size_t k = 0; k < b.mesh.lodIndices.size(); ++k) {
			int twigs = 0;
			int blocks = 0;
			const auto& level = b.mesh.lodIndices[k];
			for (size_t t = 0; t + 2 < level.size(); t += 3) {
				(b.mesh.vertices.read()[level[t]].position[1] > 2.f ? blocks : twigs) += 1;
			}
			// Each twig has 16 triangles, each block 12.
			EXPECT_TRUE(blocks == kEach * 12 || twigs == 0) << "a block dropped while twigs were left, level " << k;
			if (blocks == kEach * 12 && twigs < kEach * 16) {
				twigsAlone = true;
				EXPECT_LE(b.mesh.lodErrors[k], 3.f * kTwigRadius / extent) << "level " << k << " strays by more than a twig's thickness";
				// And has lost strokes as thick as a twig (Mesh::lodLost), a twig being many times as long as it is thick.
				ASSERT_EQ(b.mesh.lodLost.size(), b.mesh.lodIndices.size());
				EXPECT_GE(b.mesh.lodLost[k], kTwigRadius / extent) << "level " << k;
				EXPECT_LE(b.mesh.lodLost[k], 3.f * kTwigRadius / extent) << "level " << k;
			}
		}
		EXPECT_TRUE(twigsAlone) << "no level dropped twigs before blocks";
	}

	// A closed piece is as wide as its cross-sections are across: a tube bent into a quarter of a circle half a metre round,
	// four centimetres thick, is four centimetres wide, not the twenty its bend sags by; a plate sixty centimetres square and
	// a centimetre and a half thick is sixty wide, not its thickness, as seen flat it is that wide. The bent tubes go before
	// the plates, and a level that has dropped tubes alone strays by their thickness.
	TEST(MeshLod, AClosedPieceIsAsWideAsItsCrossSections) {
		Builder b;
		constexpr int kEach = 32;
		constexpr float kTubeRadius = 0.02f;
		constexpr float kBend = 0.5f;
		constexpr int kSegments = 8;
		constexpr int kSides = 8;
		for (int n = 0; n < kEach; ++n) {
			unsigned ring[kSegments + 1][kSides];
			for (int k = 0; k <= kSegments; ++k) {
				const float bend = 0.5f * 3.14159265f * static_cast<float>(k) / kSegments;
				const float centre[3] = { 2.f * static_cast<float>(n) + kBend * std::sin(bend), kBend * (1.f - std::cos(bend)), 0.f };
				const float out[3] = { -std::sin(bend), std::cos(bend), 0.f };
				for (int s = 0; s < kSides; ++s) {
					const float angle = 2.f * 3.14159265f * static_cast<float>(s) / kSides;
					ring[k][s] = b.add(centre[0] + kTubeRadius * std::cos(angle) * out[0], centre[1] + kTubeRadius * std::cos(angle) * out[1],
						kTubeRadius * std::sin(angle));
				}
			}
			for (int k = 0; k < kSegments; ++k) {
				for (int s = 0; s < kSides; ++s) {
					const int t = (s + 1) % kSides;
					b.quad(ring[k][s], ring[k][t], ring[k + 1][t], ring[k + 1][s]);
				}
			}
		}
		constexpr float kPlate[3] = { 0.6f, 0.6f, 0.015f };
		for (int n = 0; n < kEach; ++n) {
			unsigned corner[8];
			for (int i = 0; i < 8; ++i) {
				corner[i] = b.add(2.f * static_cast<float>(n) + (i & 1 ? 0.5f : -0.5f) * kPlate[0], 4.f + (i & 2 ? 0.5f : -0.5f) * kPlate[1],
					(i & 4 ? 0.5f : -0.5f) * kPlate[2]);
			}
			const int faces[6][4] = { { 1, 3, 7, 5 }, { 0, 4, 6, 2 }, { 2, 6, 7, 3 }, { 0, 1, 5, 4 }, { 4, 5, 7, 6 }, { 0, 2, 3, 1 } };
			for (const auto& face : faces) {
				b.quad(corner[face[0]], corner[face[1]], corner[face[2]], corner[face[3]]);
			}
		}
		weldMesh(b.mesh);
		buildMeshLods(b.mesh, { .errorPerLevel = 1e-5f });
		ASSERT_GE(b.mesh.lodIndices.size(), 2u) << "no levels for loose pieces";
		const float extent = 2.f * static_cast<float>(kEach - 1) + kPlate[0];
		bool tubesAlone = false;
		for (size_t k = 0; k < b.mesh.lodIndices.size(); ++k) {
			int tubes = 0;
			int plates = 0;
			const auto& level = b.mesh.lodIndices[k];
			for (size_t t = 0; t + 2 < level.size(); t += 3) {
				(b.mesh.vertices.read()[level[t]].position[1] > 2.f ? plates : tubes) += 1;
			}
			EXPECT_TRUE(plates == kEach * 12 || tubes == 0) << "a plate dropped while tubes were left, level " << k;
			if (plates == kEach * 12 && tubes < kEach * kSegments * kSides * 2) {
				tubesAlone = true;
				EXPECT_LE(b.mesh.lodErrors[k], 3.f * kTubeRadius / extent) << "level " << k << " strays by more than a tube's thickness";
			}
		}
		EXPECT_TRUE(tubesAlone) << "no level dropped tubes before plates";
	}

	// A skinned sheet's levels merge none of its vertices that bones of their own move apart: a sheet 9 x 9 vertices a tenth
	// apart, flat at rest, its middle 7 x 7 each on a bone of its own (a canvas's points), its rim on one bone. Flat, a rigid
	// sheet's middle merges away for nothing, and so did this one's, a plane where its points rose and fell. Every level whose
	// error is under the spacing (a share of its extent) keeps every middle vertex; the same sheet all on one bone still
	// simplifies as a rigid one does.
	TEST(MeshLod, ASkinnedSheetKeepsWhatBonesOfTheirOwnMoveApart) {
		constexpr int kSide = 9;
		constexpr float kStep = 0.1f;
		const auto sheet = [](const bool ownBones) {
			Builder b;
			unsigned at[kSide][kSide];
			for (int i = 0; i < kSide; ++i) {
				for (int j = 0; j < kSide; ++j) {
					at[i][j] = b.add(static_cast<float>(i) * kStep, 0.f, static_cast<float>(j) * kStep);
					auto& v = b.mesh.vertices.edit()[at[i][j]];
					const bool rim = i == 0 || j == 0 || i == kSide - 1 || j == kSide - 1;
					v.normal = Math::Vec3{ 0.f, 1.f, 0.f };
					v.boneIDs[0] = ownBones && !rim ? 1 + i * kSide + j : 0;
					v.weights[0] = 1.f;
				}
			}
			for (int i = 0; i + 1 < kSide; ++i) {
				for (int j = 0; j + 1 < kSide; ++j) {
					b.quad(at[i][j], at[i][j + 1], at[i + 1][j + 1], at[i + 1][j]);
				}
			}
			weldMesh(b.mesh);
			buildMeshLods(b.mesh);
			return b.mesh;
		};
		const auto rigid = sheet(false);
		ASSERT_FALSE(rigid.lodIndices.empty()) << "a flat sheet on one bone simplifies";
		EXPECT_LT(rigid.lodErrors[0], 1e-3f);
		EXPECT_LE(rigid.lodIndices[0].size(), rigid.indices.size() / 2);

		const auto cloth = sheet(true);
		const float spacing = kStep / (kStep * static_cast<float>(kSide - 1));
		for (size_t k = 0; k < cloth.lodIndices.size(); ++k) {
			if (cloth.lodErrors[k] >= spacing) {
				continue;
			}
			std::vector<char> used(cloth.vertices.size(), 0);
			for (const auto index : cloth.lodIndices[k]) {
				used[index] = 1;
			}
			for (size_t v = 0; v < cloth.vertices.size(); ++v) {
				if (cloth.vertices.read()[v].boneIDs[0] > 0) {
					EXPECT_TRUE(used[v]) << "a middle vertex merged away at level " << k << " with error " << cloth.lodErrors[k];
				}
			}
		}
	}

	// The copy the dense patch is drawn over (TerrainPatch::host), where it reaches into the patch's square, is drawn at
	// its full detail whatever its levels lose, and asks the streaming for it: the patch hides the mesh by putting the
	// mesh's own vertices inside the square under it. Flat ground lost nothing to its coarsest level and was drawn so under
	// the camera, its large triangles half under and half over the square's edge.
	TEST(LodRule, ThePatchHostUnderThePatchIsDrawnWhole) {
		std::string cull;
		ASSERT_TRUE(FileSystem::readFile("shaders/gpu_cull.cs", cull));
		const auto host = cull.find("sfePatchHostWhole(instance.entity, view.patchHost, view.patchSquare");
		ASSERT_NE(host, std::string::npos) << "gpu_cull.cs no longer knows the patch's host";
		std::string need;
		ASSERT_TRUE(FileSystem::readFile("shaders/gpu_need.cs", need));
		const auto asks = need.find("sfePatchHostWhole(instance.entity, step.patchHost, step.patchSquare");
		ASSERT_NE(asks, std::string::npos) << "gpu_need.cs no longer asks for the patch's host whole";
		EXPECT_NE(need.find("pixels = kWholePixels;", asks), std::string::npos);
		const auto whole = cull.find("level = 0u;", host);
		EXPECT_NE(whole, std::string::npos);
		EXPECT_LT(cull.find("draw = draw && level == mesh.lodIndex;"), std::string::npos);
		EXPECT_GT(cull.find("draw = draw && level == mesh.lodIndex;"), whole) << "the level is picked after it is drawn";
	}

	// Every transparent copy is in one batch whatever its mesh, as they are sorted together: each asks for its own mesh's
	// levels, not the batch's, whose mesh is only the first one's. By the batch's, all the others stayed at their coarsest.
	TEST(LodRule, ATransparentCopyAsksForItsOwnMesh) {
		std::string need;
		ASSERT_TRUE(FileSystem::readFile("shaders/gpu_need.cs", need));
		const auto each = need.find("SfeSceneInstance instance = instances[slot];");
		ASSERT_NE(each, std::string::npos);
		EXPECT_NE(need.find("GpuMesh mesh = meshes[instance.mesh];", each), std::string::npos);
		EXPECT_NE(need.find("uint chain = instance.mesh - mesh.lodIndex;", each), std::string::npos);
	}

	// The scene's cull takes the rule instead of a copy of its own, with GpuMesh's errors as they are.
	TEST(LodRule, TheCullShaderTakesTheRule) {
		std::string cull;
		ASSERT_TRUE(FileSystem::readFile("shaders/gpu_cull.cs", cull));
		EXPECT_NE(cull.find("#include \"sfe_lod.glsl\""), std::string::npos);
		EXPECT_NE(cull.find("sfeLodAllowed("), std::string::npos);
		EXPECT_NE(cull.find("sfeLodLevel("), std::string::npos);
		EXPECT_EQ(cull.find("lodErrors["), std::string::npos) << "gpu_cull.cs picks a level by a rule of its own";

		// Both culls judge a copy by its nearest point, and what the streaming asks for is judged alike: by the middle, one
		// who stands at the end of a long thing is far from it.
		for (const auto& [path, distance] : { std::pair{ "shaders/gpu_cull.cs", "sfeCopyDistance(mesh, m, instance.boneOffset, view.lodOrigin.xyz)" },
				 std::pair{ "shaders/scene_copies.cs", "sfeMeshDistance(mesh, m, view.lodOrigin.xyz)" },
				 std::pair{ "shaders/gpu_need.cs", "sfeCopyDistance(mesh, m, instance.boneOffset, step.eye.xyz)" },
				 std::pair{ "shaders/scene_need.cs", "sfeMeshDistance(mesh, m, step.eye.xyz)" } }) {
			std::string text;
			ASSERT_TRUE(FileSystem::readFile(path, text));
			EXPECT_NE(text.find(distance), std::string::npos) << path;
		}

		std::string rule;
		ASSERT_TRUE(FileSystem::readFile("shaders/sfe_lod.glsl", rule));
		std::smatch errors;
		ASSERT_TRUE(std::regex_search(rule, errors, std::regex(R"(float errors\[(\d+)\])")));
		EXPECT_EQ(std::stoul(errors[1].str()), kSfeMeshLodErrors) << "sfe_lod.glsl's errors are not GpuMesh::lodErrors";
	}

	// Many at once, the next run given them from the file: each the levels it has made alone, its whole mesh's triangles in the
	// order they were put in too. A file of other meshes, or one cut short, is none.
	TEST(MeshLod, ManyKeptAreAsEachMadeAlone) {
		constexpr int kMeshes = 6;
		constexpr MeshLodOptions kOptions{ .errorPerLevel = 0.02f, .lockBorder = true };
		const auto wavy = [](const int which) {
			constexpr int n = 33;
			Builder b;
			for (int j = 0; j < n; ++j) {
				for (int i = 0; i < n; ++i) {
					const float x = static_cast<float>(i) / (n - 1), z = static_cast<float>(j) / (n - 1);
					b.add(x, 0.05f * std::sin(static_cast<float>(3 + which) * x) * std::cos(5.f * z), z);
				}
			}
			for (unsigned j = 0; j + 1 < n; ++j) {
				for (unsigned i = 0; i + 1 < n; ++i) {
					const unsigned a = j * n + i;
					b.quad(a, a + n, a + n + 1, a + 1);
				}
			}
			return b.mesh;
		};
		std::vector<Mesh<Vertex3D>> alone, made, read;
		for (int k = 0; k < kMeshes; ++k) {
			alone.push_back(wavy(k));
			made.push_back(wavy(k));
			read.push_back(wavy(k));
			buildMeshLods(alone.back(), kOptions);
			ASSERT_FALSE(alone.back().lodIndices.empty());
		}
		const auto pointers = [](std::vector<Mesh<Vertex3D>>& meshes) {
			std::vector<Mesh<Vertex3D>*> to;
			for (auto& mesh : meshes) {
				to.push_back(&mesh);
			}
			return to;
		};
		const auto same = [&](const std::vector<Mesh<Vertex3D>>& meshes) {
			for (size_t k = 0; k < meshes.size(); ++k) {
				SCOPED_TRACE(k);
				EXPECT_EQ(meshes[k].indices, alone[k].indices);
				EXPECT_EQ(meshes[k].lodIndices, alone[k].lodIndices);
				EXPECT_EQ(meshes[k].lodErrors, alone[k].lodErrors);
				EXPECT_EQ(meshes[k].lodLost, alone[k].lodLost);
				EXPECT_EQ(meshes[k].detail, alone[k].detail);
			}
		};
		const auto file = std::filesystem::temp_directory_path() / "sfe_mesh_lods_test.bin";
		std::error_code ec;
		std::filesystem::remove(file, ec);
		buildMeshLods(pointers(made), kOptions, file.string());
		same(made);
		ASSERT_TRUE(std::filesystem::exists(file));
		const auto written = std::filesystem::last_write_time(file);
		buildMeshLods(pointers(read), kOptions, file.string());
		same(read);
		EXPECT_EQ(std::filesystem::last_write_time(file), written) << "made again";

		std::filesystem::resize_file(file, std::filesystem::file_size(file) / 2);
		std::vector<Mesh<Vertex3D>> again;
		for (int k = 0; k < kMeshes; ++k) {
			again.push_back(wavy(k));
		}
		buildMeshLods(pointers(again), kOptions, file.string());
		same(again);
		std::filesystem::remove(file, ec);
	}
}
