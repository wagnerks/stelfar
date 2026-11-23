#include "MeshLod.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <vector>

#include <meshoptimizer.h>

namespace SFE {
	namespace {
		// Each level aims for this share of the triangles of the level above.
		constexpr float kRatio = 0.5f;
		// Past this the simplifier is collapsing the shapes the silhouette is made of, and the win no longer
		// matters anyway.
		constexpr size_t kMinIndices = 96;
		// Deep enough that a piece a few pixels across draws a hundred triangles or so, not a thousand: which level is
		// drawn is its error on screen, so a level more is never seen, only cheaper when small.
		constexpr size_t kMaxLevels = 6;
		// A level has to be meaningfully cheaper than the one above to be worth an id and an instance slot.
		constexpr float kKeepBelow = 0.9f;
		// texCoords and normal sit next to each other in Vertex3D, so one pointer covers both. Collapsing on
		// position alone folds a shoulder into a sleeve and drags the texture across the seam with it, which
		// reads as a grey smear on a model at middle distance.
		constexpr size_t kAttributeCount = 5;
		constexpr float kAttributeWeights[kAttributeCount] = { 0.5f, 0.5f, 0.25f, 0.25f, 0.25f };
		// A skinned mesh's vertices carry, besides those, what moves them (skinnedAttributes): each bone on one of this many
		// axes, as long as the part of the mesh it moves is wide over how long its edges are.
		constexpr size_t kSkinWays = 12;
		constexpr size_t kSkinnedCount = kAttributeCount + kSkinWays;
		constexpr float kSkinnedWeights[kSkinnedCount] = { 0.5f, 0.5f, 0.25f, 0.25f, 0.25f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f, 1.f };
		// The steps a vertex's attributes are compared on when welding: a tenth of a millimetre, about a quarter of a
		// degree of a unit vector, a ten-thousandth of a texture, a 256th of a weight or a colour.
		constexpr float kWeldPosition = 1e-4f;
		constexpr float kWeldDirection = 1.f / 256.f;
		constexpr float kWeldTexCoord = 1e-4f;
		constexpr float kWeldShare = 1.f / 256.f;
		// markOneSided draws a mesh from the six axes and the eight corners of a cube round it, each view this many pixels
		// across, and lets back faces be this share of all it sees: a tin bucket's, through the open ends of its handle's
		// wire and the slit between its bottom and its wall (0.75%), not a sheet's or an open box's. Over the models of
		// a large outdoor scene, a level of detail whose thin walls crossed was seen on 254 parts; 172 of them come out
		// one-sided by this, half a percent would have left 161, and more than this gains next to none. A part that
		// comes out so changes on at most this share of its pixels at full detail.
		constexpr int kSideViewPixels = 96;
		constexpr float kSideBackShare = 0.01f;
		// A mesh of loose pieces -- a tree's needle sprays, a bush's leaves: cards of a few triangles each, every card's
		// edge a border of the surface -- is one the simplifier cannot collapse: each card is already as simple as it
		// goes. Its levels drop whole pieces instead (droppingPieces), fewer than this many pieces being no such mesh.
		constexpr size_t kMinPieces = 16;
		// ... and a level keeps at least this many of them.
		constexpr size_t kKeptPieces = 4;

		float dot3(const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }
		void cross3(const float* a, const float* b, float* out) {
			out[0] = a[1] * b[2] - a[2] * b[1];
			out[1] = a[2] * b[0] - a[0] * b[2];
			out[2] = a[0] * b[1] - a[1] * b[0];
		}
		void normalize3(float* a) {
			const float length = std::sqrt(dot3(a, a));
			if (length > 0.f) {
				for (int i = 0; i < 3; ++i) {
					a[i] /= length;
				}
			}
		}

		// Closed and facing out: with the corners at one place one vertex (the copies a seam keeps apart differ only in
		// what they carry), every edge walked twice, once each way, and the volume the surface wraps positive.
		bool closedFacingOut(const Mesh<Vertex3D>& mesh, const size_t corners) {
			std::vector<unsigned int> shadow(corners);
			meshopt_generateShadowIndexBuffer(shadow.data(), mesh.indices.data(), corners, &mesh.vertices[0].position[0],
				mesh.vertices.size(), sizeof(float) * 3, sizeof(Vertex3D));
			struct Edge {
				uint64_t key; // the lower vertex high, the higher low
				int way;      // +1 walked from the lower, -1 from the higher
			};
			std::vector<Edge> edges;
			edges.reserve(corners);
			double volume = 0.0;
			for (size_t t = 0; t < corners; t += 3) {
				const unsigned int tri[3] = { shadow[t], shadow[t + 1], shadow[t + 2] };
				if (tri[0] == tri[1] || tri[1] == tri[2] || tri[0] == tri[2]) {
					continue;
				}
				for (int k = 0; k < 3; ++k) {
					const unsigned int a = tri[k];
					const unsigned int b = tri[(k + 1) % 3];
					edges.push_back({ (uint64_t{ (std::min)(a, b) } << 32) | (std::max)(a, b), a < b ? 1 : -1 });
				}
				const auto& p0 = mesh.vertices[tri[0]].position;
				const auto& p1 = mesh.vertices[tri[1]].position;
				const auto& p2 = mesh.vertices[tri[2]].position;
				volume += static_cast<double>(p0[0]) * (static_cast<double>(p1[1]) * p2[2] - static_cast<double>(p1[2]) * p2[1])
					- static_cast<double>(p0[1]) * (static_cast<double>(p1[0]) * p2[2] - static_cast<double>(p1[2]) * p2[0])
					+ static_cast<double>(p0[2]) * (static_cast<double>(p1[0]) * p2[1] - static_cast<double>(p1[1]) * p2[0]);
			}
			if (edges.empty() || volume <= 0.0) {
				return false;
			}
			std::sort(edges.begin(), edges.end(), [](const Edge& x, const Edge& y) { return x.key < y.key; });
			for (size_t i = 0; i < edges.size();) {
				size_t j = i;
				int ways = 0;
				while (j < edges.size() && edges[j].key == edges[i].key) {
					ways += edges[j++].way;
				}
				if (j - i != 2 || ways != 0) {
					return false;
				}
				i = j;
			}
			return true;
		}

		// Drawn at full detail from all round it, the nearest surface a pixel: the share of what is seen that is a back face.
		float seenBackShare(const Mesh<Vertex3D>& mesh, const size_t corners) {
			float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (const auto& v : mesh.vertices) {
				for (int i = 0; i < 3; ++i) {
					lo[i] = (std::min)(lo[i], v.position[i]);
					hi[i] = (std::max)(hi[i], v.position[i]);
				}
			}
			const float centre[3] = { (lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f };
			float radius = 0.f;
			for (const auto& v : mesh.vertices) {
				const float d[3] = { v.position[0] - centre[0], v.position[1] - centre[1], v.position[2] - centre[2] };
				radius = (std::max)(radius, std::sqrt(dot3(d, d)));
			}
			if (radius <= 0.f) {
				return 1.f;
			}

			constexpr int n = kSideViewPixels;
			constexpr float kViews[14][3] = {
				{ 1, 0, 0 }, { -1, 0, 0 }, { 0, 1, 0 }, { 0, -1, 0 }, { 0, 0, 1 }, { 0, 0, -1 },
				{ 1, 1, 1 }, { 1, 1, -1 }, { 1, -1, 1 }, { 1, -1, -1 }, { -1, 1, 1 }, { -1, 1, -1 }, { -1, -1, 1 }, { -1, -1, -1 },
			};
			std::vector<float> depth(static_cast<size_t>(n) * n);
			std::vector<int8_t> facing(static_cast<size_t>(n) * n);
			const float scale = (n * 0.5f - 1.f) / radius;
			size_t seen = 0;
			size_t back = 0;
			for (const auto& view : kViews) {
				// Looking along `dir`; `right` and `up` span the picture.
				float dir[3] = { view[0], view[1], view[2] };
				normalize3(dir);
				const float upAxis[3] = { 0.f, std::fabs(dir[1]) > 0.99f ? 0.f : 1.f, std::fabs(dir[1]) > 0.99f ? 1.f : 0.f };
				float right[3];
				float up[3];
				cross3(dir, upAxis, right);
				normalize3(right);
				cross3(right, dir, up);
				std::fill(depth.begin(), depth.end(), std::numeric_limits<float>::max());
				std::fill(facing.begin(), facing.end(), int8_t{ 0 });
				for (size_t t = 0; t < corners; t += 3) {
					const float* p[3] = { &mesh.vertices[mesh.indices[t]].position[0], &mesh.vertices[mesh.indices[t + 1]].position[0],
						&mesh.vertices[mesh.indices[t + 2]].position[0] };
					const float e1[3] = { p[1][0] - p[0][0], p[1][1] - p[0][1], p[1][2] - p[0][2] };
					const float e2[3] = { p[2][0] - p[0][0], p[2][1] - p[0][1], p[2][2] - p[0][2] };
					float normal[3];
					cross3(e1, e2, normal);
					const int8_t front = dot3(normal, dir) < 0.f ? 1 : -1;
					float x[3];
					float y[3];
					float z[3];
					for (int k = 0; k < 3; ++k) {
						const float d[3] = { p[k][0] - centre[0], p[k][1] - centre[1], p[k][2] - centre[2] };
						x[k] = n * 0.5f + dot3(d, right) * scale;
						y[k] = n * 0.5f - dot3(d, up) * scale;
						z[k] = dot3(d, dir);
					}
					const float area = (x[1] - x[0]) * (y[2] - y[0]) - (x[2] - x[0]) * (y[1] - y[0]);
					if (std::fabs(area) < 1e-8f) {
						continue;
					}
					const int x0 = (std::max)(0, static_cast<int>(std::floor((std::min)({ x[0], x[1], x[2] }))));
					const int x1 = (std::min)(n - 1, static_cast<int>(std::ceil((std::max)({ x[0], x[1], x[2] }))));
					const int y0 = (std::max)(0, static_cast<int>(std::floor((std::min)({ y[0], y[1], y[2] }))));
					const int y1 = (std::min)(n - 1, static_cast<int>(std::ceil((std::max)({ y[0], y[1], y[2] }))));
					for (int py = y0; py <= y1; ++py) {
						for (int px = x0; px <= x1; ++px) {
							const float cx = static_cast<float>(px) + 0.5f;
							const float cy = static_cast<float>(py) + 0.5f;
							const float w0 = ((x[1] - cx) * (y[2] - cy) - (x[2] - cx) * (y[1] - cy)) / area;
							const float w1 = ((x[2] - cx) * (y[0] - cy) - (x[0] - cx) * (y[2] - cy)) / area;
							const float w2 = 1.f - w0 - w1;
							if (w0 < 0.f || w1 < 0.f || w2 < 0.f) {
								continue;
							}
							const size_t pixel = static_cast<size_t>(py) * n + px;
							const float at = w0 * z[0] + w1 * z[1] + w2 * z[2];
							if (at < depth[pixel]) {
								depth[pixel] = at;
								facing[pixel] = front;
							}
						}
					}
				}
				for (const auto f : facing) {
					seen += f != 0 ? 1u : 0u;
					back += f < 0 ? 1u : 0u;
				}
			}
			return seen ? static_cast<float>(back) / static_cast<float>(seen) : 1.f;
		}
	}

	void weldMesh(Mesh<Vertex3D>& mesh) {
		if (mesh.indices.empty() || mesh.vertices.empty()) {
			return;
		}
		// Copies of a corner apart only by float noise, a normal a hundredth of a degree off, are one vertex: they are
		// compared on their attributes rounded to steps no eye tells apart, and one copy is kept. A mesh exported a
		// triangle at a time (a car body, as some exporters write it) otherwise keeps three vertices a triangle, shaded
		// three times over, and no edge shared for the simplifier to collapse.
		const auto round = [](float& value, const float step) { value = std::round(value / step) * step + 0.f; };
		std::vector<Vertex3D> keys = mesh.vertices;
		for (auto& v : keys) {
			for (int i = 0; i < 3; ++i) {
				round(v.position[i], kWeldPosition);
				round(v.normal[i], kWeldDirection);
				round(v.tangent[i], kWeldDirection);
				round(v.biTangent[i], kWeldDirection);
			}
			for (int i = 0; i < 2; ++i) {
				round(v.texCoords[i], kWeldTexCoord);
				round(v.texCoords1[i], kWeldTexCoord);
			}
			for (int i = 0; i < 4; ++i) {
				round(v.weights[i], kWeldShare);
				round(v.color[i], kWeldShare);
			}
		}
		std::vector<unsigned int> remap(mesh.vertices.size());
		const size_t unique = meshopt_generateVertexRemap(remap.data(), mesh.indices.data(), mesh.indices.size(),
			keys.data(), keys.size(), sizeof(Vertex3D));
		if (unique >= mesh.vertices.size()) {
			return;
		}
		std::vector<unsigned int> indices(mesh.indices.size());
		meshopt_remapIndexBuffer(indices.data(), mesh.indices.data(), mesh.indices.size(), remap.data());
		std::vector<Vertex3D> vertices(unique);
		meshopt_remapVertexBuffer(vertices.data(), mesh.vertices.data(), mesh.vertices.size(), sizeof(Vertex3D), remap.data());
		mesh.indices = std::move(indices);
		mesh.vertices = std::move(vertices);
	}

	namespace {
		// The levels past `source` (the last the simplifier reached, `total` its error) of a mesh of loose pieces: each
		// drops the smallest of the pieces left, as many as take it to kRatio of the triangles of the one above, and its
		// error is the biggest piece it has dropped as a share of the mesh's extent (its longest side) -- the share of it a
		// level may stray by, by which one is drawn (sfe_lod.glsl), so a piece goes once it is too small on screen to be
		// missed. A piece is the triangles joined by corners at one place, whatever they carry (a box's faces split at its
		// sharp edges, each its own normals, are one box); its size its own longest side.
		void dropPieces(Mesh<Vertex3D>& mesh, const std::vector<unsigned int>& source, float total, size_t levels) {
			std::vector<unsigned int> at(source.size());
			meshopt_generateShadowIndexBuffer(at.data(), source.data(), source.size(), &mesh.vertices[0].position[0],
				mesh.vertices.size(), sizeof(float) * 3, sizeof(Vertex3D));
			std::vector<unsigned int> root(mesh.vertices.size());
			for (unsigned int i = 0; i < root.size(); ++i) {
				root[i] = i;
			}
			const auto find = [&](unsigned int v) {
				while (root[v] != v) {
					root[v] = root[root[v]];
					v = root[v];
				}
				return v;
			};
			for (size_t t = 0; t + 2 < at.size(); t += 3) {
				const unsigned int a = find(at[t]);
				root[find(at[t + 1])] = a;
				root[find(at[t + 2])] = a;
			}
			struct Piece {
				float lo[3]{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
				float hi[3]{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
				size_t indices = 0;
				float size = 0.f;
			};
			std::vector<int> pieceOf(mesh.vertices.size(), -1);
			std::vector<Piece> pieces;
			std::vector<int> triangleOf(source.size() / 3);
			float lo[3]{ std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float hi[3]{ std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (size_t t = 0; t + 2 < source.size(); t += 3) {
				const unsigned int r = find(at[t]);
				if (pieceOf[r] < 0) {
					pieceOf[r] = static_cast<int>(pieces.size());
					pieces.emplace_back();
				}
				auto& piece = pieces[pieceOf[r]];
				triangleOf[t / 3] = pieceOf[r];
				piece.indices += 3;
				for (size_t k = 0; k < 3; ++k) {
					const auto& p = mesh.vertices[source[t + k]].position;
					for (int a = 0; a < 3; ++a) {
						piece.lo[a] = (std::min)(piece.lo[a], p[a]);
						piece.hi[a] = (std::max)(piece.hi[a], p[a]);
						lo[a] = (std::min)(lo[a], p[a]);
						hi[a] = (std::max)(hi[a], p[a]);
					}
				}
			}
			if (pieces.size() < kMinPieces) {
				return;
			}
			const float extent = (std::max)({ hi[0] - lo[0], hi[1] - lo[1], hi[2] - lo[2], 1e-6f });
			std::vector<size_t> order(pieces.size());
			for (size_t i = 0; i < pieces.size(); ++i) {
				auto& piece = pieces[i];
				piece.size = (std::max)({ piece.hi[0] - piece.lo[0], piece.hi[1] - piece.lo[1], piece.hi[2] - piece.lo[2] });
				order[i] = i;
			}
			std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return pieces[a].size < pieces[b].size; });
			std::vector<char> dropped(pieces.size(), 0);
			size_t next = 0;
			size_t left = source.size();
			for (size_t level = 0; level < levels; ++level) {
				const size_t target = static_cast<size_t>(static_cast<float>(left) * kRatio);
				float biggest = 0.f;
				while (left > target && pieces.size() - next > kKeptPieces) {
					const auto& piece = pieces[order[next]];
					dropped[order[next]] = 1;
					left -= piece.indices;
					biggest = (std::max)(biggest, piece.size);
					++next;
				}
				if (left < kMinIndices || biggest == 0.f) {
					break;
				}
				std::vector<unsigned int> kept;
				kept.reserve(left);
				for (size_t t = 0; t + 2 < source.size(); t += 3) {
					if (!dropped[triangleOf[t / 3]]) {
						kept.insert(kept.end(), { source[t], source[t + 1], source[t + 2] });
					}
				}
				total = (std::max)(total, biggest / extent);
				mesh.lodIndices.push_back(std::move(kept));
				mesh.lodErrors.push_back(total);
				if (pieces.size() - next <= kKeptPieces) {
					break;
				}
			}
		}
	}

	namespace {
		// A skinned mesh's attributes for the simplifier, none for a rigid one: each vertex's texture place and normal, as a
		// rigid one's, then what moves it. A vertex merged away goes where the bones of those left round it take it: where
		// those are its own bones nothing changes, so vertices one bone moves merge as a rigid mesh's do; where they are
		// other bones, it strays as far as those parts move apart, about as far as they are wide (a canvas's points, each a
		// patch of its own, flat at rest, merged into one plane, its lining showing through when they rose). So each bone
		// is an axis of kSkinWays, no two bones that meet at an edge on one (colourOf), as long as the part of the mesh it
		// moves is wide over how long its edges are, and a vertex is its bones' axes by its weights. The simplifier counts an
		// attribute's change of 1 along an edge as a move of that edge's length, so a merge across two bones costs about as
		// much as their parts are wide; along a blend from one bone to the next only the blend's bend costs, as a texture's.
		std::vector<float> skinnedAttributes(const Mesh<Vertex3D>& mesh) {
			int most = -1;
			for (const auto& v : mesh.vertices) {
				for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
					if (v.boneIDs[i] >= 0 && v.weights[i] > 0.f) {
						most = (std::max)(most, v.boneIDs[i]);
					}
				}
			}
			if (most < 0) {
				return {};
			}
			const auto moves = [](const Vertex3D& v, const int i) { return v.boneIDs[i] >= 0 && v.weights[i] > 0.f; };
			const size_t bones = static_cast<size_t>(most) + 1;

			// Each vertex a patch of the surface as wide as its edges are long: a bone that moves one vertex alone moves the
			// surface round it, not a point of no width. And which bones meet at an edge.
			std::vector<double> edges(mesh.vertices.size(), 0.0);
			std::vector<int> ends(mesh.vertices.size(), 0);
			std::vector<std::vector<int>> meets(bones);
			for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
				for (size_t k = 0; k < 3; ++k) {
					const auto& a = mesh.vertices[mesh.indices[t + k]];
					const auto& b = mesh.vertices[mesh.indices[t + (k + 1) % 3]];
					double square = 0.0;
					for (int c = 0; c < 3; ++c) {
						const double off = a.position[c] - b.position[c];
						square += off * off;
					}
					const double length = std::sqrt(square);
					edges[mesh.indices[t + k]] += length;
					edges[mesh.indices[t + (k + 1) % 3]] += length;
					++ends[mesh.indices[t + k]];
					++ends[mesh.indices[t + (k + 1) % 3]];
					for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
						for (int j = 0; j < MAX_BONE_INFLUENCE; ++j) {
							if (moves(a, i) && moves(b, j) && a.boneIDs[i] != b.boneIDs[j]) {
								meets[static_cast<size_t>(a.boneIDs[i])].push_back(b.boneIDs[j]);
								meets[static_cast<size_t>(b.boneIDs[j])].push_back(a.boneIDs[i]);
							}
						}
					}
				}
			}

			// How wide each bone's part is (the root of the mean square, by its weights, of its vertices' distances from
			// their middle and of the patch each is) and how long its edges are (their patches' mean).
			struct Part {
				double weight = 0.0;
				double at[3]{ 0.0, 0.0, 0.0 };
				double spread = 0.0;
				double patch = 0.0;
			};
			std::vector<Part> parts(bones);
			for (const auto& v : mesh.vertices) {
				for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
					if (moves(v, i)) {
						auto& part = parts[static_cast<size_t>(v.boneIDs[i])];
						part.weight += v.weights[i];
						for (int a = 0; a < 3; ++a) {
							part.at[a] += static_cast<double>(v.weights[i]) * v.position[a];
						}
					}
				}
			}
			for (auto& part : parts) {
				for (auto& a : part.at) {
					a = part.weight > 0.0 ? a / part.weight : 0.0;
				}
			}
			for (size_t k = 0; k < mesh.vertices.size(); ++k) {
				const auto& v = mesh.vertices[k];
				const double patch = ends[k] > 0 ? edges[k] / ends[k] : 0.0;
				for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
					if (moves(v, i)) {
						auto& part = parts[static_cast<size_t>(v.boneIDs[i])];
						double square = patch * patch;
						for (int a = 0; a < 3; ++a) {
							const double off = v.position[a] - part.at[a];
							square += off * off;
						}
						part.spread += static_cast<double>(v.weights[i]) * square;
						part.patch += static_cast<double>(v.weights[i]) * patch;
					}
				}
			}

			// Each bone's axis: the first not taken by a bone it meets that has one already, or, all taken, the one the
			// fewest of them have.
			std::vector<int> colourOf(bones, -1);
			for (size_t b = 0; b < bones; ++b) {
				if (parts[b].weight <= 0.0) {
					continue;
				}
				std::array<int, kSkinWays> taken{};
				for (const int other : meets[b]) {
					if (colourOf[static_cast<size_t>(other)] >= 0) {
						++taken[static_cast<size_t>(colourOf[static_cast<size_t>(other)])];
					}
				}
				const auto free = std::find(taken.begin(), taken.end(), 0);
				colourOf[b] = static_cast<int>((free != taken.end() ? free : std::min_element(taken.begin(), taken.end())) - taken.begin());
			}
			std::vector<float> scale(bones, 0.f);
			for (size_t b = 0; b < bones; ++b) {
				const auto& part = parts[b];
				if (part.weight > 0.0 && part.patch > 0.0) {
					scale[b] = static_cast<float>(std::sqrt(part.spread / part.weight) / (part.patch / part.weight));
				}
			}

			std::vector<float> attributes(mesh.vertices.size() * kSkinnedCount, 0.f);
			for (size_t k = 0; k < mesh.vertices.size(); ++k) {
				const auto& v = mesh.vertices[k];
				float* out = &attributes[k * kSkinnedCount];
				out[0] = v.texCoords[0];
				out[1] = v.texCoords[1];
				for (int a = 0; a < 3; ++a) {
					out[2 + a] = v.normal[a];
				}
				float total = 0.f;
				for (int i = 0; i < MAX_BONE_INFLUENCE; ++i) {
					if (moves(v, i)) {
						total += v.weights[i];
					}
				}
				for (int i = 0; i < MAX_BONE_INFLUENCE && total > 0.f; ++i) {
					if (moves(v, i)) {
						const auto b = static_cast<size_t>(v.boneIDs[i]);
						out[kAttributeCount + static_cast<size_t>(colourOf[b])] += v.weights[i] / total * scale[b];
					}
				}
			}
			return attributes;
		}
	}

	void buildMeshLods(Mesh<Vertex3D>& mesh, const MeshLodOptions& options) {
		mesh.lodIndices.clear();
		mesh.lodErrors.clear();
		if (mesh.indices.size() < kMinIndices * 2 || mesh.vertices.empty()) {
			return;
		}
		const auto skin = skinnedAttributes(mesh);
		const float* attributes = skin.empty() ? &mesh.vertices[0].texCoords[0] : skin.data();
		const size_t attributeStride = skin.empty() ? sizeof(Vertex3D) : kSkinnedCount * sizeof(float);
		const float* attributeWeights = skin.empty() ? kAttributeWeights : kSkinnedWeights;
		const size_t attributeCount = skin.empty() ? kAttributeCount : kSkinnedCount;

		std::vector<unsigned int> source = mesh.indices;
		// Each level is simplified from the one before, so its error from the full mesh is at most the sum of the steps'.
		float total = 0.f;
		for (size_t level = 0; level < kMaxLevels; ++level) {
			const size_t target = static_cast<size_t>(static_cast<float>(source.size()) * kRatio) / 3u * 3u;
			if (target < kMinIndices) {
				break;
			}
			std::vector<unsigned int> simplified(source.size());
			float error = 0.f;
			const size_t count = meshopt_simplifyWithAttributes(simplified.data(), source.data(), source.size(),
				&mesh.vertices[0].position[0], mesh.vertices.size(), sizeof(Vertex3D),
				attributes, attributeStride, attributeWeights, attributeCount, nullptr,
				target, options.errorPerLevel * static_cast<float>(1u << level), options.lockBorder ? meshopt_SimplifyLockBorder : 0, &error);
			// It stops early on a mesh it cannot collapse further without breaking the surface. Whatever it
			// did reach is the last level: another one would be the same triangles under a different id. A mesh of
			// loose pieces goes on by dropping them.
			if (count == 0 || static_cast<float>(count) > static_cast<float>(source.size()) * kKeepBelow) {
				dropPieces(mesh, source, total, kMaxLevels - level);
				break;
			}
			simplified.resize(count);
			source = simplified;
			mesh.lodIndices.push_back(std::move(simplified));
			total += error;
			mesh.lodErrors.push_back(total);
		}
	}

	void markOneSided(Mesh<Vertex3D>& mesh) {
		mesh.oneSided = false;
		const size_t corners = mesh.indices.size() / 3 * 3;
		if (corners == 0 || mesh.vertices.empty()) {
			return;
		}
		if (closedFacingOut(mesh, corners)) {
			mesh.oneSided = true;
			return;
		}
		// A skinned mesh takes other shapes than this one, and what is seen of this one says nothing of those.
		for (const auto& v : mesh.vertices) {
			if (v.boneIDs[0] >= 0) {
				return;
			}
		}
		mesh.oneSided = seenBackShare(mesh, corners) <= kSideBackShare;
	}
}
