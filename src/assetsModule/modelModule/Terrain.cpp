#include "Terrain.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <numeric>
#include <span>
#include <string>
#include <unordered_map>
#include <vector>

#include "assetsModule/AssetsManager.h"
#include "assetsModule/TextureHandler.h"
#include "assetsModule/modelModule/Extras.h"
#include "assetsModule/modelModule/MeshLod.h"
#include "assetsModule/modelModule/MeshVaoRegistry.h"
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

		// The vertices a field is drawn by, a sample each, moved off its place by the field's shifts, if it has them
		// (HeightfieldComponent::shifts).
		struct Drawn {
			explicit Drawn(const SFE::ComponentsModule::HeightfieldComponent& field)
				: n(field.samples), step(field.size / static_cast<float>(field.samples - 1)), half(field.size * 0.5f), heights(*field.heights),
				  shifts(field.shifts && field.shifts->size() >= 3 * static_cast<size_t>(field.samples) * static_cast<size_t>(field.samples) ? field.shifts.get() : nullptr) {}

			size_t at(const int i, const int j) const { return static_cast<size_t>(std::clamp(j, 0, n - 1)) * n + std::clamp(i, 0, n - 1); }
			float heightOf(const int i, const int j) const { return heights[at(i, j)]; }
			SFE::Math::Vec3 shiftOf(const int i, const int j) const {
				if (!shifts) {
					return { 0.f, 0.f, 0.f };
				}
				const size_t first = 3 * at(i, j);
				return { (*shifts)[first], (*shifts)[first + 1], (*shifts)[first + 2] };
			}
			SFE::Math::Vec3 placeOf(const int i, const int j) const {
				const auto shift = shiftOf(i, j);
				return { -half + static_cast<float>(std::clamp(i, 0, n - 1)) * step + shift.x, heightOf(i, j) + shift.y,
					-half + static_cast<float>(std::clamp(j, 0, n - 1)) * step + shift.z };
			}
			// Whether the ground round a sample is moved off the grid: its normal then from where its neighbours are drawn.
			bool movedNear(const int i, const int j) const {
				for (int b = -1; b <= 1; ++b) {
					for (int a = -1; a <= 1; ++a) {
						const auto shift = shiftOf(i + a, j + b);
						if (shift.x != 0.f || shift.y != 0.f || shift.z != 0.f) {
							return true;
						}
					}
				}
				return false;
			}
			SFE::Vertex3D vertex(const int i, const int j) const {
				SFE::Vertex3D v{};
				if (shifts && movedNear(i, j)) {
					// Moved, or beside one moved: square to where the vertices a sample either side are drawn.
					v.position = placeOf(i, j);
					const auto alongX = placeOf(i + 1, j) - placeOf(i - 1, j);
					const auto alongZ = placeOf(i, j + 1) - placeOf(i, j - 1);
					v.normal = SFE::Math::normalize(SFE::Math::cross(alongZ, alongX));
					v.tangent = SFE::Math::normalize(alongX);
				}
				else {
					const float y = heightOf(i, j);
					v.position = { -half + i * step, y, -half + j * step };
					const float dx = vertexSlope(heightOf(i - 1, j), y, heightOf(i + 1, j), step);
					const float dz = vertexSlope(heightOf(i, j - 1), y, heightOf(i, j + 1), step);
					v.normal = SFE::Math::normalize(SFE::Math::Vec3{ -dx, 1.f, -dz });
					v.tangent = SFE::Math::normalize(SFE::Math::Vec3{ 1.f, dx, 0.f });
				}
				v.biTangent = SFE::Math::cross(v.normal, v.tangent);
				v.texCoords = { v.position.x, v.position.z };
				v.texCoords1 = { v.position.y, 0.f };
				return v;
			}

			const int n;
			const float step;
			const float half;
			const std::vector<float>& heights;
			const std::vector<float>* shifts;
		};

		// The samples of the mesh's piece (cx, cz), from its first corner to its last.
		struct Piece {
			int i0, j0, i1, j1;
			int side() const { return i1 - i0 + 1; }
		};
		Piece pieceAt(const int cx, const int cz, const int n) {
			return { cx * kTerrainChunkCells, cz * kTerrainChunkCells, (std::min)((cx + 1) * kTerrainChunkCells, n - 1), (std::min)((cz + 1) * kTerrainChunkCells, n - 1) };
		}
		// Which of them a mesh is, among its node's own data (MeshObject::extras).
		constexpr const char* kPieceExtra = "chunk";

		SFE::FrustumModule::AABB boxOf(const std::span<const SFE::Vertex3D> vertices) {
			SFE::Math::Vec3 lo = vertices.front().position;
			SFE::Math::Vec3 hi = lo;
			for (const auto& v : vertices) {
				for (int axis = 0; axis < 3; ++axis) {
					lo[axis] = (std::min)(lo[axis], v.position[axis]);
					hi[axis] = (std::max)(hi[axis], v.position[axis]);
				}
			}
			return SFE::FrustumModule::AABB(lo, hi);
		}

		// How far each of a piece's levels, triangles over a grid `side` vertices wide, strays from `vertices`, up or down, a
		// share of its longest side (Mesh::lodErrors): at the vertices a level leaves out, how far its triangle there passes them.
		// Never less than the level before it.
		std::vector<float> straying(const std::vector<std::vector<unsigned int>>& levels, const std::vector<SFE::Vertex3D>& vertices, const int side) {
			const auto box = boxOf(vertices);
			const float extent = (std::max)({ 2.f * box.extents.x, 2.f * box.extents.y, 2.f * box.extents.z, 1e-6f });
			std::vector<float> errors;
			float worst = 0.f;
			for (const auto& level : levels) {
				for (size_t t = 0; t + 2 < level.size(); t += 3) {
					const auto across = [&](const int k) { return static_cast<int>(level[t + k]) % side; };
					const auto along = [&](const int k) { return static_cast<int>(level[t + k]) / side; };
					const auto height = [&](const int k) { return vertices[level[t + k]].position.y; };
					const int ax = across(0), az = along(0), bx = across(1), bz = along(1), cx = across(2), cz = along(2);
					const int area = (bx - ax) * (cz - az) - (bz - az) * (cx - ax);
					if (area == 0) {
						continue;
					}
					for (int z = (std::min)({ az, bz, cz }); z <= (std::max)({ az, bz, cz }); ++z) {
						for (int x = (std::min)({ ax, bx, cx }); x <= (std::max)({ ax, bx, cx }); ++x) {
							const float b = static_cast<float>((x - ax) * (cz - az) - (z - az) * (cx - ax)) / static_cast<float>(area);
							const float c = static_cast<float>((bx - ax) * (z - az) - (bz - az) * (x - ax)) / static_cast<float>(area);
							if (b < 0.f || c < 0.f || b + c > 1.f) {
								continue;
							}
							const float drawn = height(0) + (height(1) - height(0)) * b + (height(2) - height(0)) * c;
							worst = (std::max)(worst, std::fabs(drawn - vertices[static_cast<size_t>(z) * side + x].position.y) / extent);
						}
					}
				}
				errors.push_back(worst);
			}
			return errors;
		}

		// The heights what is drawn of a field shows, by its key: those it was made of until it is laid anew (heightfieldRelaid),
		// which its textures are made again of too, with a device made anew.
		std::mutex gShownMutex;
		std::unordered_map<uint64_t, std::shared_ptr<const std::vector<float>>> gShown;

		std::string heightsName(const uint64_t key, const bool finer) {
			return (finer ? "builtin:heightfield:heights:" : "builtin:heightfield:samples:") + std::to_string(key);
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
		const Drawn drawn(field);
		// Each cell split as the field's diagonals say.
		const bool split = field.diagonals && field.diagonals->size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);
		const bool finer = field.fine && field.fine->cells.size() >= static_cast<size_t>(n - 1) * static_cast<size_t>(n - 1);

		// Square chunks of kTerrainChunkCells cells, each a mesh of its own with its own levels of detail: the scene
		// culls them one by one and picks each one's level by its own distance. One mesh for the whole terrain was
		// always drawn whole, at full detail, into the G-buffer and every shadow cascade.
		const int chunkCells = kTerrainChunkCells;
		const int chunks = (n - 1 + chunkCells - 1) / chunkCells;
		std::vector<SFE::MeshObject3D> chunkMeshes(static_cast<size_t>(chunks) * chunks);
		for (int cz = 0; cz < chunks; ++cz) {
			for (int cx = 0; cx < chunks; ++cx) {
				auto& object = chunkMeshes[static_cast<size_t>(cz) * chunks + cx];
				object.extras[kPieceExtra] = std::to_string(cx) + " " + std::to_string(cz);
				auto& chunk = object.mesh;
				const auto [i0, j0, i1, j1] = pieceAt(cx, cz, n);
				const int side = i1 - i0 + 1;
				std::vector<SFE::Vertex3D> vertices;
				vertices.reserve(static_cast<size_t>(side) * static_cast<size_t>(j1 - j0 + 1));
				for (int j = j0; j <= j1; ++j) {
					for (int i = i0; i <= i1; ++i) {
						vertices.push_back(drawn.vertex(i, j));
					}
				}
				chunk.vertices = std::move(vertices);
				chunk.indices.reserve(static_cast<size_t>(i1 - i0) * static_cast<size_t>(j1 - j0) * 6);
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
			const auto vertices = chunkMeshes[c].mesh.vertices.read();
			const float x = vertices.front().position.x + vertices.back().position.x;
			const float z = vertices.front().position.z + vertices.back().position.z;
			return x * x + z * z;
		};
		std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return fromMiddle(a) < fromMiddle(b); });
		SFE::Tree<SFE::MeshObject3D> tree;
		for (auto c = order.rbegin(); c != order.rend(); ++c) {
			auto& chunk = chunkMeshes[*c];
			chunk.material = material;
			chunk.mesh.detail = 1.f; // one unbroken surface
			chunk.aabb = boxOf(chunk.mesh.vertices.read());
			tree.addChild(std::move(chunk));
		}
		return assets->createAsset<Model>(assetPath, std::move(tree), Armature{}, std::vector<Animation>{});
	}

	SFE::Render::TextureHandle heightfieldHeightsTexture(const SFE::ComponentsModule::HeightfieldComponent& field, const bool finer) {
		const std::string name = heightsName(field.key, finer);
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
		desc.always = "the ground is shaped by it every frame";
		// The cells given finer under the heights (sfe_scatter.glsl, sfeScatterGround): as many rows again, a texel a cell,
		// 1 + which square is its own or 0, the row's last texel of the first of them the pieces a cell's side is cut into;
		// then the squares, one height after another along the rows.
		auto under = std::make_shared<std::vector<float>>();
		if (finer && field.fine && field.fine->per > 0 && !field.fine->heights.empty() && field.fine->cells.size() >= (n - 1) * (n - 1)) {
			const auto& fine = *field.fine;
			const size_t rows = (fine.heights.size() + n - 1) / n;
			under->assign(n * (n + rows), 0.f);
			for (size_t j = 0; j + 1 < n; ++j) {
				for (size_t i = 0; i + 1 < n; ++i) {
					(*under)[n * j + i] = static_cast<float>(fine.cells[j * (n - 1) + i] + 1);
				}
			}
			(*under)[n - 1] = static_cast<float>(fine.per);
			std::copy(fine.heights.begin(), fine.heights.end(), under->begin() + static_cast<std::ptrdiff_t>(n * n));
			desc.height = static_cast<uint32_t>(2 * n + rows);
		}
		auto* texture = assets->createAsset<Texture>(name);
		// Made again with each device from the heights the field is shown by then.
		{
			std::lock_guard lock(gShownMutex);
			gShown.try_emplace(field.key, field.heights);
		}
		TextureHandler::madeBy(*texture, [desc, n, under, key = field.key](Texture& made) {
			std::shared_ptr<const std::vector<float>> heights;
			{
				std::lock_guard lock(gShownMutex);
				heights = gShown.at(key);
			}
			if (under->empty()) {
				made.texture = SFE::Engine::instance()->rhi()->createTexture(desc, heights->data());
				return;
			}
			std::vector<float> texels(heights->begin(), heights->begin() + static_cast<std::ptrdiff_t>(n * n));
			texels.insert(texels.end(), under->begin(), under->end());
			made.texture = SFE::Engine::instance()->rhi()->createTexture(desc, texels.data());
		});
		return texture->texture;
	}

	void heightfieldRelaid(const SFE::ComponentsModule::HeightfieldComponent& field, const std::vector<SFE::MeshObject3D*>& pieces,
		const int x, const int z, const int width, const int depth) {
		const int n = field.samples;
		if (n < 2 || !field.heights || field.heights->size() < static_cast<size_t>(n) * static_cast<size_t>(n) || width < 1 || depth < 1 || x < 0 || z < 0
			|| x + width > n || z + depth > n) {
			return;
		}
		{
			std::lock_guard lock(gShownMutex);
			gShown[field.key] = field.heights;
		}
		std::vector<float> texels(static_cast<size_t>(width) * static_cast<size_t>(depth));
		for (int row = 0; row < depth; ++row) {
			std::copy_n(field.heights->begin() + static_cast<std::ptrdiff_t>(z + row) * n + x, width, texels.begin() + static_cast<std::ptrdiff_t>(row) * width);
		}
		for (const bool finer : { true, false }) {
			const auto* texture = AssetsManager::instance()->getAsset<Texture>(heightsName(field.key, finer));
			if (texture && texture->texture) {
				SFE::Engine::instance()->rhi()->updateTexture(texture->texture, static_cast<uint32_t>(x), static_cast<uint32_t>(z), static_cast<uint32_t>(width),
					static_cast<uint32_t>(depth), SFE::Render::TextureFormat::R32F, texels.data());
			}
		}
		const Drawn drawn(field);
		for (auto* object : pieces) {
			const auto which = object ? extraNumbers(object->extras, kPieceExtra) : std::vector<float>{};
			if (which.size() != 2) {
				continue;
			}
			const auto piece = pieceAt(static_cast<int>(which[0]), static_cast<int>(which[1]), n);
			// A sample's normal is its neighbours' too.
			if (x - 1 > piece.i1 || x + width < piece.i0 || z - 1 > piece.j1 || z + depth < piece.j0) {
				continue;
			}
			std::vector<SFE::Vertex3D> vertices;
			vertices.reserve(static_cast<size_t>(piece.side()) * static_cast<size_t>(piece.j1 - piece.j0 + 1));
			for (int j = piece.j0; j <= piece.j1; ++j) {
				for (int i = piece.i0; i <= piece.i1; ++i) {
					vertices.push_back(drawn.vertex(i, j));
				}
			}
			object->aabb = boxOf(vertices);
			auto errors = straying(object->mesh.lodIndices, vertices, piece.side());
			SFE::MeshVaoRegistry::instance()->reshape(&object->mesh, std::move(vertices), std::move(errors));
		}
	}

	bool heightfieldShown(const SFE::ComponentsModule::HeightfieldComponent& field) {
		std::lock_guard lock(gShownMutex);
		const auto shown = gShown.find(field.key);
		return shown == gShown.end() || shown->second == field.heights || !field.heights || *shown->second == *field.heights;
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
