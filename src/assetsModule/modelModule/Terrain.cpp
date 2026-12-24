#include "Terrain.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <string>
#include <vector>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/Model.h"
#include "componentsModule/HeightfieldComponent.h"
#include "core/BinaryCache.h"
#include "core/Engine.h"
#include "logsModule/logger.h"
#include "mathModule/Smooth.h"
#include "multithreading/Tasks.h"

namespace AssetsModule {
	namespace {
		// The ground's slope at a sample along one axis, from the heights a cell before and after it, for its vertex's
		// normal. Where the ground bends, the mean of its two sides' slopes (central differences). Where it breaks -- a
		// pad's wall, a kerb, a ditch's side, its slope turning by over kBreakFrom a metre across the sample -- the
		// steeper side's, all of it by kBreakWhole: central differences smeared a step over the rows either side of it,
		// so a wall one cell wide had half its slope at both its rows of vertices and was shaded half turned to the sky,
		// lit where it is turned from the sun. The cells either side of a wall then turn from flat to the wall's slope
		// within a cell, and the terrain's shader shades those by their own triangles (g_buffer_terrain.fs). The forest
		// map's ground nowhere breaks by over 1.4 a metre, the test range's walls by 4 to 32. A sample with both sides
		// as steep (a ridge one cell wide) keeps the mean. g_buffer_ground.vs makes the same vertices.
		constexpr float kBreakFrom = 2.f;
		constexpr float kBreakWhole = 4.f;

		float vertexSlope(const float before, const float here, const float after, const float step) {
			const float down = (here - before) / step;
			const float up = (after - here) / step;
			const float mean = 0.5f * (down + up);
			const float steeper = std::fabs(down) > std::fabs(up) ? down : std::fabs(up) > std::fabs(down) ? up : mean;
			return mean + (steeper - mean) * SFE::Math::smooth(kBreakFrom, kBreakWhole, std::fabs(up - down) / step);
		}
	}

	float heightfieldHeight(const std::vector<float>& heights, const int samples, const float size, const float x, const float z, float* slopeX, float* slopeZ) {
		// Asked where no point is (a coordinate not a number: something gone wrong upstream), it answers as with no heights
		// rather than reading past them.
		if (samples < 2 || heights.size() < static_cast<size_t>(samples) * static_cast<size_t>(samples) || !std::isfinite(x) || !std::isfinite(z)) {
			if (slopeX) {
				*slopeX = 0.f;
			}
			if (slopeZ) {
				*slopeZ = 0.f;
			}
			return 0.f;
		}
		const int n = samples;
		const float step = size / static_cast<float>(n - 1);
		const float half = size * 0.5f;
		const float gx = std::clamp((x + half) / step, 0.f, static_cast<float>(n - 1) - 1e-3f);
		const float gz = std::clamp((z + half) / step, 0.f, static_cast<float>(n - 1) - 1e-3f);
		const int i = static_cast<int>(gx);
		const int j = static_cast<int>(gz);
		const float fx = gx - static_cast<float>(i);
		const float fz = gz - static_cast<float>(j);
		const auto corner = [&](int ci, int cj) { return heights[static_cast<size_t>(cj) * n + ci]; };
		const float a = corner(i, j);
		const float b = corner(i + 1, j);
		const float c = corner(i, j + 1);
		const float d = corner(i + 1, j + 1);
		// The cell is split along its b-c diagonal, as the mesh indexes it.
		float h = 0.f;
		float dx = 0.f;
		float dz = 0.f;
		if (fx + fz <= 1.f) {
			h = a + (b - a) * fx + (c - a) * fz;
			dx = b - a;
			dz = c - a;
		}
		else {
			h = d + (c - d) * (1.f - fx) + (b - d) * (1.f - fz);
			dx = d - c;
			dz = d - b;
		}
		if (slopeX) {
			*slopeX = dx / step;
		}
		if (slopeZ) {
			*slopeZ = dz / step;
		}
		return h;
	}

	Model* heightfieldModel(const SFE::ComponentsModule::HeightfieldComponent& field, const SFE::Material& material, const std::string& assetPath) {
		auto* assets = AssetsManager::instance();
		if (auto* existing = assets->getAsset<Model>(assetPath)) {
			return existing;
		}
		const int n = field.samples;
		if (n < 2 || !field.heights || field.heights->size() < static_cast<size_t>(n) * static_cast<size_t>(n)) {
			SFE::LogsModule::Logger::LOG_ERROR("heightfieldModel: %s is no field of heights (%d samples a side, %d heights)", assetPath.c_str(), n,
				field.heights ? static_cast<int>(field.heights->size()) : 0);
			return nullptr;
		}
		const float step = field.size / static_cast<float>(n - 1);
		const float half = field.size * 0.5f;
		const auto& heights = *field.heights;
		const auto heightOf = [&](int i, int j) {
			return heights[static_cast<size_t>(std::clamp(j, 0, n - 1)) * n + std::clamp(i, 0, n - 1)];
		};
		// Each vertex moved off its place by the field's shifts, if it has them (HeightfieldComponent::shifts), and each
		// cell split as its diagonals say.
		const bool shifted = field.shifts && field.shifts->size() >= 3 * static_cast<size_t>(n) * static_cast<size_t>(n);
		const bool split = field.diagonals && field.diagonals->size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);
		const auto shiftOf = [&](int i, int j) {
			if (!shifted) {
				return SFE::Math::Vec3{ 0.f, 0.f, 0.f };
			}
			const size_t at = 3 * (static_cast<size_t>(std::clamp(j, 0, n - 1)) * n + std::clamp(i, 0, n - 1));
			return SFE::Math::Vec3{ (*field.shifts)[at], (*field.shifts)[at + 1], (*field.shifts)[at + 2] };
		};
		const auto placeOf = [&](int i, int j) {
			const auto shift = shiftOf(i, j);
			return SFE::Math::Vec3{ -half + static_cast<float>(std::clamp(i, 0, n - 1)) * step + shift.x, heightOf(i, j) + shift.y,
				-half + static_cast<float>(std::clamp(j, 0, n - 1)) * step + shift.z };
		};
		const bool finer = field.fine && field.fine->cells.size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);
		// Whether the ground round a sample is moved off the grid: its normal then from where its neighbours are drawn.
		const auto movedNear = [&](int i, int j) {
			for (int b = -1; b <= 1; ++b) {
				for (int a = -1; a <= 1; ++a) {
					const auto shift = shiftOf(i + a, j + b);
					if (shift.x != 0.f || shift.y != 0.f || shift.z != 0.f) {
						return true;
					}
				}
			}
			return false;
		};

		// Square chunks of kTerrainChunkCells cells, each a mesh of its own with its own levels of detail: the scene
		// culls them one by one and picks each one's level by its own distance. One mesh for the whole terrain was
		// always drawn whole, at full detail, into the G-buffer and every shadow cascade.
		const int chunkCells = kTerrainChunkCells;
		const int chunks = (n - 1 + chunkCells - 1) / chunkCells;
		std::vector<SFE::MeshObject3D> chunkMeshes(static_cast<size_t>(chunks) * chunks);
		for (int cz = 0; cz < chunks; ++cz) {
			for (int cx = 0; cx < chunks; ++cx) {
				auto& chunk = chunkMeshes[static_cast<size_t>(cz) * chunks + cx].mesh;
				const int i0 = cx * chunkCells;
				const int j0 = cz * chunkCells;
				const int i1 = (std::min)(i0 + chunkCells, n - 1);
				const int j1 = (std::min)(j0 + chunkCells, n - 1);
				const int side = i1 - i0 + 1;
				for (int j = j0; j <= j1; ++j) {
					for (int i = i0; i <= i1; ++i) {
						const float x = -half + i * step;
						const float z = -half + j * step;
						const float y = heightOf(i, j);
						SFE::Vertex3D v{};
						v.position = { x, y, z };
						if (shifted && movedNear(i, j)) {
							// Moved, or beside one moved: square to where the vertices a sample either side are drawn.
							v.position = placeOf(i, j);
							const auto alongX = placeOf(i + 1, j) - placeOf(i - 1, j);
							const auto alongZ = placeOf(i, j + 1) - placeOf(i, j - 1);
							v.normal = SFE::Math::normalize(SFE::Math::cross(alongZ, alongX));
							v.tangent = SFE::Math::normalize(alongX);
						}
						else {
							const float dx = vertexSlope(heightOf(i - 1, j), y, heightOf(i + 1, j), step);
							const float dz = vertexSlope(heightOf(i, j - 1), y, heightOf(i, j + 1), step);
							v.normal = SFE::Math::normalize(SFE::Math::Vec3{ -dx, 1.f, -dz });
							v.tangent = SFE::Math::normalize(SFE::Math::Vec3{ 1.f, dx, 0.f });
						}
						v.biTangent = SFE::Math::cross(v.normal, v.tangent);
						v.texCoords = { v.position.x, v.position.z };
						v.texCoords1 = { v.position.y, 0.f };
						chunk.vertices.push_back(v);
					}
				}
				for (int j = 0; j < j1 - j0; ++j) {
					for (int i = 0; i < i1 - i0; ++i) {
						// Given finer: a model of the application's draws it.
						if (finer && field.fine->cells[static_cast<size_t>(j0 + j) * (n - 1) + (i0 + i)] >= 0) {
							continue;
						}
						const unsigned a = static_cast<unsigned>(j * side + i);
						const unsigned b = a + 1;
						const unsigned c = a + static_cast<unsigned>(side);
						const unsigned d = c + 1;
						// Counter-clockwise seen from above; across from a to d where the field says so.
						const bool across = split && (*field.diagonals)[static_cast<size_t>(j0 + j) * (n - 1) + (i0 + i)] != 0;
						const std::array<unsigned, 6> order = across ? std::array<unsigned, 6>{ a, c, d, a, d, b } : std::array<unsigned, 6>{ a, c, b, b, c, d };
						for (const unsigned idx : order) {
							chunk.indices.push_back(idx);
						}
					}
				}
			}
		}
		// The vertices are all distinct, so there is nothing to weld. Every chunk's levels together take a while, so
		// they come from the cache when they can.
		// "2": the levels' errors kept with them. "3": vertices moved onto creases, cells split along them.
		const auto lodFile = SFE::BinaryCache::path("terrain_chunk_lods3", field.key ^ static_cast<uint64_t>(chunkCells));
		bool cached = false;
		if (SFE::BinaryCache::Reader reader(lodFile); reader) {
			for (auto& chunk : chunkMeshes) {
				uint64_t levels = 0;
				reader.value(levels);
				chunk.mesh.lodIndices.resize(static_cast<size_t>((std::min)(levels, uint64_t{ 8 })));
				for (auto& level : chunk.mesh.lodIndices) {
					reader.vector(level);
				}
				reader.vector(chunk.mesh.lodErrors);
			}
			cached = static_cast<bool>(reader);
		}
		if (!cached) {
			// Edges locked, so neighbouring chunks at different levels still meet; and a small error, since a chunk
			// is large on screen long after an object of its size would have dropped a level.
			const SFE::MeshLodOptions options{ .errorPerLevel = 0.005f, .lockBorder = true };
			SFE::Tasks::forEach(chunkMeshes.begin(), chunkMeshes.end(), [&](SFE::MeshObject3D& chunk) {
				SFE::buildMeshLods(chunk.mesh, options);
			});
			SFE::BinaryCache::Writer writer(lodFile);
			for (const auto& chunk : chunkMeshes) {
				writer.value(static_cast<uint64_t>(chunk.mesh.lodIndices.size()));
				for (const auto& level : chunk.mesh.lodIndices) {
					writer.vector(level);
				}
				writer.vector(chunk.mesh.lodErrors);
			}
			writer.commit();
		}

		// The root holds nothing; every chunk is a child with the material and its own bounds. The model lists them from
		// the middle out, the one round the middle first: the camera is mostly near a heightfield's middle, so the ground
		// nearer it goes up and is drawn first, and the depth test turns away what it hides before it is shaded.
		// Tree::addChild puts each child in front of those before it, so they are put in the other way, from the outside
		// in.
		std::vector<size_t> order(chunkMeshes.size());
		std::iota(order.begin(), order.end(), size_t{ 0 });
		const auto fromMiddle = [&](const size_t c) {
			// Twice the chunk's middle, from its first and last vertices, its opposite corners.
			const auto& vertices = chunkMeshes[c].mesh.vertices;
			const float x = vertices.front().position.x + vertices.back().position.x;
			const float z = vertices.front().position.z + vertices.back().position.z;
			return x * x + z * z;
		};
		std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return fromMiddle(a) < fromMiddle(b); });
		SFE::Tree<SFE::MeshObject3D> tree;
		for (auto c = order.rbegin(); c != order.rend(); ++c) {
			auto& chunk = chunkMeshes[*c];
			SFE::Math::Vec3 lo = chunk.mesh.vertices.front().position;
			SFE::Math::Vec3 hi = lo;
			for (const auto& v : chunk.mesh.vertices) {
				for (int axis = 0; axis < 3; ++axis) {
					lo[axis] = (std::min)(lo[axis], v.position[axis]);
					hi[axis] = (std::max)(hi[axis], v.position[axis]);
				}
			}
			chunk.material = material;
			chunk.aabb = SFE::FrustumModule::AABB(lo, hi);
			tree.addChild(std::move(chunk));
		}
		return assets->createAsset<Model>(assetPath, std::move(tree), Armature{}, std::vector<Animation>{});
	}

	SFE::Render::TextureHandle heightfieldHeightsTexture(const SFE::ComponentsModule::HeightfieldComponent& field) {
		const std::string name = "builtin:heightfield:heights:" + std::to_string(field.key);
		auto* assets = AssetsManager::instance();
		if (auto* texture = assets->getAsset<Texture>(name)) {
			return texture->texture;
		}
		const auto n = static_cast<size_t>((std::max)(field.samples, 0));
		if (!field.heights || n < 2 || field.heights->size() < n * n) {
			return {};
		}
		SFE::Render::TextureDesc desc;
		desc.width = static_cast<uint32_t>(n);
		desc.height = static_cast<uint32_t>(n);
		desc.format = SFE::Render::TextureFormat::R32F;
		desc.usage = SFE::Render::TextureUsage::Sampled;
		desc.debugName = "Heightfield heights";
		// The cells given finer under the heights (sfe_scatter.glsl, sfeScatterGround): as many rows again, a texel a cell,
		// 1 + which square is its own or 0, the row's last texel of the first of them the pieces a cell's side is cut into;
		// then the squares, one height after another along the rows.
		auto heights = field.heights;
		if (field.fine && field.fine->per > 0 && !field.fine->heights.empty() && field.fine->cells.size() >= (n - 1) * (n - 1)) {
			const auto& fine = *field.fine;
			const size_t rows = (fine.heights.size() + n - 1) / n;
			auto texels = std::make_shared<std::vector<float>>(n * (2 * n + rows), 0.f);
			std::copy_n(field.heights->begin(), n * n, texels->begin());
			for (size_t j = 0; j + 1 < n; ++j) {
				for (size_t i = 0; i + 1 < n; ++i) {
					(*texels)[n * (n + j) + i] = static_cast<float>(fine.cells[j * (n - 1) + i] + 1);
				}
			}
			(*texels)[n * n + n - 1] = static_cast<float>(fine.per);
			std::copy(fine.heights.begin(), fine.heights.end(), texels->begin() + static_cast<std::ptrdiff_t>(2 * n * n));
			desc.height = static_cast<uint32_t>(2 * n + rows);
			heights = std::move(texels);
		}
		auto* texture = assets->createAsset<Texture>(name);
		// Made again with each device from the heights it was made of.
		TextureHandler::madeBy(*texture, [desc, heights](Texture& made) {
			made.texture = SFE::Engine::instance()->rhi()->createTexture(desc, heights->data());
		});
		return texture->texture;
	}

	std::vector<float> heightfieldShiftTexels(const SFE::ComponentsModule::HeightfieldComponent& field) {
		const int n = field.samples;
		const size_t count = n < 2 ? 0 : static_cast<size_t>(n) * static_cast<size_t>(n);
		const bool shifted = field.shifts && field.shifts->size() >= 3 * count;
		const bool split = field.diagonals && field.diagonals->size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);
		const bool finer = field.fine && field.fine->cells.size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);
		std::vector<float> texels;
		if (count == 0 || (!shifted && !split && !finer)) {
			return texels;
		}
		texels.assign(4 * count, 0.f);
		for (int j = 0; j < n; ++j) {
			for (int i = 0; i < n; ++i) {
				const size_t at = static_cast<size_t>(j) * n + i;
				if (shifted) {
					texels[4 * at] = (*field.shifts)[3 * at];
					texels[4 * at + 1] = (*field.shifts)[3 * at + 1];
					texels[4 * at + 2] = (*field.shifts)[3 * at + 2];
				}
				if (split && i < n - 1 && j < n - 1 && (*field.diagonals)[static_cast<size_t>(j) * (n - 1) + i] != 0) {
					texels[4 * at + 3] = 1.f;
				}
				if (finer && i < n - 1 && j < n - 1 && field.fine->cells[static_cast<size_t>(j) * (n - 1) + i] >= 0) {
					texels[4 * at + 3] += 2.f;
				}
			}
		}
		return texels;
	}
}
