#include "MeshLod.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

#include <meshoptimizer.h>

#include "core/BinaryCache.h"
#include "mathModule/Angles.h"
#include "multithreading/Tasks.h"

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
		// A mesh of loose pieces drops whole ones (kLoosePiecesLeast, MeshLod.h); a level keeps at least the widest few.
		constexpr size_t kMinPieces = kLoosePiecesLeast;
		constexpr size_t kKeptPieces = kLoosePiecesKept;
		// How far below the simplifier's limit a level looks for the narrowest a loose piece may be and stay, in halves of
		// an octave (buildMeshLods): 16, down to a 256th of it.
		constexpr int kNarrowSteps = 16;
		// A closed piece's width (strokeWidth) by its cross-sections at this many of its triangles, evenly along its list,
		// each across this many ways at right angles to its thickness; the width this share of its area is within.
		constexpr size_t kWidthSamples = 64;
		constexpr int kWidthWays = 4;
		constexpr float kWidthShare = 0.9f;
		// A piece a level has none of left counts as lost (Mesh::lodLost) when it is a stroke: closed, and at least this many
		// times as long as it is wide. A twig gone takes a line of its whole width out of the picture. A block, about as
		// long as it is wide, gone is a speck, an edge moved by its size; and an open piece is a sheet, a card whose picture
		// is cut out of it -- a frond of needles, a spray of leaves -- whose width is not what shows, gone from a crown of
		// them the others round it cover.
		constexpr float kStrokeLength = 4.f;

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
			const auto meshVertices = mesh.vertices.read();
			std::vector<unsigned int> shadow(corners);
			meshopt_generateShadowIndexBuffer(shadow.data(), mesh.indices.data(), corners, &meshVertices[0].position[0],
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
				const auto& p0 = meshVertices[tri[0]].position;
				const auto& p1 = meshVertices[tri[1]].position;
				const auto& p2 = meshVertices[tri[2]].position;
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
			const auto meshVertices = mesh.vertices.read();
			float lo[3] = { std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max() };
			float hi[3] = { std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest() };
			for (const auto& v : meshVertices) {
				for (int i = 0; i < 3; ++i) {
					lo[i] = (std::min)(lo[i], v.position[i]);
					hi[i] = (std::max)(hi[i], v.position[i]);
				}
			}
			const float centre[3] = { (lo[0] + hi[0]) * 0.5f, (lo[1] + hi[1]) * 0.5f, (lo[2] + hi[2]) * 0.5f };
			float radius = 0.f;
			for (const auto& v : meshVertices) {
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
					const float* p[3] = { &meshVertices[mesh.indices[t]].position[0], &meshVertices[mesh.indices[t + 1]].position[0],
						&meshVertices[mesh.indices[t + 2]].position[0] };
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
		const auto meshVertices = mesh.vertices.read();
		if (mesh.indices.empty() || mesh.vertices.empty()) {
			return;
		}
		// Copies of a corner apart only by float noise, a normal a hundredth of a degree off, are one vertex: they are
		// compared on their attributes rounded to steps no eye tells apart, and one copy is kept. A mesh exported a
		// triangle at a time (a car body, as some exporters write it) otherwise keeps three vertices a triangle, shaded
		// three times over, and no edge shared for the simplifier to collapse.
		const auto round = [](float& value, const float step) { value = std::round(value / step) * step + 0.f; };
		std::vector<Vertex3D> keys(meshVertices.begin(), meshVertices.end());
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
		meshopt_remapVertexBuffer(vertices.data(), meshVertices.data(), mesh.vertices.size(), sizeof(Vertex3D), remap.data());
		mesh.indices = std::move(indices);
		mesh.vertices = std::move(vertices);
	}

	namespace {
		// A piece's sides along its own axes (the covariance of its corners'), shortest first: the second a straight
		// branch's thickness, a card's width, a block's as good as its size; the last its length.
		std::array<float, 3> sidesOf(const std::vector<std::array<float, 3>>& corners) {
			double mean[3]{};
			for (const auto& p : corners) {
				for (int a = 0; a < 3; ++a) {
					mean[a] += p[a];
				}
			}
			for (double& m : mean) {
				m /= static_cast<double>((std::max)(corners.size(), size_t{ 1 }));
			}
			// The covariance, then its axes by Jacobi rotations: a symmetric 3 x 3 settles in a few sweeps.
			double c[3][3]{};
			for (const auto& p : corners) {
				for (int i = 0; i < 3; ++i) {
					for (int j = 0; j < 3; ++j) {
						c[i][j] += (p[i] - mean[i]) * (p[j] - mean[j]);
					}
				}
			}
			double axes[3][3] = { { 1, 0, 0 }, { 0, 1, 0 }, { 0, 0, 1 } }; // columns
			for (int sweep = 0; sweep < 16; ++sweep) {
				const double off = c[0][1] * c[0][1] + c[0][2] * c[0][2] + c[1][2] * c[1][2];
				if (off < 1e-24) {
					break;
				}
				for (int p = 0; p < 2; ++p) {
					for (int q = p + 1; q < 3; ++q) {
						if (std::abs(c[p][q]) < 1e-30) {
							continue;
						}
						const double theta = (c[q][q] - c[p][p]) / (2.0 * c[p][q]);
						const double t = (theta >= 0.0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt(theta * theta + 1.0));
						const double cs = 1.0 / std::sqrt(t * t + 1.0);
						const double sn = t * cs;
						for (int k = 0; k < 3; ++k) {
							const double kp = c[k][p];
							const double kq = c[k][q];
							c[k][p] = cs * kp - sn * kq;
							c[k][q] = sn * kp + cs * kq;
						}
						for (int k = 0; k < 3; ++k) {
							const double pk = c[p][k];
							const double qk = c[q][k];
							c[p][k] = cs * pk - sn * qk;
							c[q][k] = sn * pk + cs * qk;
						}
						for (int k = 0; k < 3; ++k) {
							const double kp = axes[k][p];
							const double kq = axes[k][q];
							axes[k][p] = cs * kp - sn * kq;
							axes[k][q] = sn * kp + cs * kq;
						}
					}
				}
			}
			std::array<float, 3> sides{};
			for (int a = 0; a < 3; ++a) {
				double lo = std::numeric_limits<double>::max();
				double hi = std::numeric_limits<double>::lowest();
				for (const auto& p : corners) {
					const double along = p[0] * axes[0][a] + p[1] * axes[1][a] + p[2] * axes[2][a];
					lo = (std::min)(lo, along);
					hi = (std::max)(hi, along);
				}
				sides[a] = static_cast<float>(hi - lo);
			}
			std::sort(sides.begin(), sides.end());
			return sides;
		}
		float secondSide(const std::vector<std::array<float, 3>>& corners) {
			return sidesOf(corners)[1];
		}

		// The nearest a ray from `from` along `dir` meets one of the triangles of `corners` (three corners to a triangle)
		// farther than `beyond`; infinity where it meets none (Moller and Trumbore's test).
		float rayMeets(const std::vector<std::array<float, 3>>& corners, const float* from, const float* dir, const float beyond) {
			float nearest = std::numeric_limits<float>::infinity();
			for (size_t t = 0; t + 2 < corners.size(); t += 3) {
				const float* a = corners[t].data();
				float e1[3];
				float e2[3];
				float s[3];
				for (int i = 0; i < 3; ++i) {
					e1[i] = corners[t + 1][i] - a[i];
					e2[i] = corners[t + 2][i] - a[i];
					s[i] = from[i] - a[i];
				}
				float p[3];
				cross3(dir, e2, p);
				const float det = dot3(e1, p);
				if (std::abs(det) < 1e-24f) {
					continue;
				}
				const float u = dot3(s, p) / det;
				if (u < 0.f || u > 1.f) {
					continue;
				}
				float q[3];
				cross3(s, e1, q);
				const float v = dot3(dir, q) / det;
				if (v < 0.f || u + v > 1.f) {
					continue;
				}
				const float at = dot3(e2, q) / det;
				if (at > beyond && at < nearest) {
					nearest = at;
				}
			}
			return nearest;
		}

		// The width of the stroke a piece leaves on the screen. A piece gone takes its stroke with it: the pixels it changes
		// along its length are as many as its width, as an edge moved by that much changes along its own length -- so its
		// width is how far the surface strays where it went, by the measure the levels are drawn by (sfe_lod.glsl) -- and
		// what the level has lost (markLost), drawn by a budget of its own, as a stroke gone is not an edge moved. By its
		// length, a twig of a few centimetres half a metre long went no nearer than an edge moved by half a metre would,
		// and a tree's branches, each a tube the simplifier cannot narrow further, stayed whole to the distance its picture
		// takes over.
		// An open piece's -- a card, a leaf -- is its second side. A closed one's is what its cross-sections are across:
		// from triangles taken along it, a ray inward to the wall across (its thickness there), and from the middle of that
		// the shortest way across at right angles to it (its breadth there); a tube's is its girth, a plate's its breadth,
		// never its thickness, as a plate seen flat is as wide as it is. Its width is what kWidthShare of its area is
		// within. Its second side was the sag of a bent branch, and the spread of a twig's fan welded into one piece:
		// over a 25-year spruce's bark, 42 of 6374 triangles in pieces narrower than 2 cm by it, 3540 by their
		// cross-sections.
		// `solid`, when given, says whether it is closed, its rays meeting its other wall over half its area.
		float strokeWidth(const std::vector<std::array<float, 3>>& corners, bool* solid = nullptr) {
			const float second = secondSide(corners);
			const size_t triangles = corners.size() / 3;
			const size_t samples = (std::min)(triangles, kWidthSamples);
			// Each sample's width and area.
			std::vector<std::pair<float, float>> widths;
			widths.reserve(samples);
			float sampled = 0.f;
			float met = 0.f;
			for (size_t k = 0; k < samples; ++k) {
				const size_t t = 3 * (samples > 1 ? k * (triangles - 1) / (samples - 1) : 0);
				float e1[3];
				float e2[3];
				float middle[3];
				for (int i = 0; i < 3; ++i) {
					e1[i] = corners[t + 1][i] - corners[t][i];
					e2[i] = corners[t + 2][i] - corners[t][i];
					middle[i] = (corners[t][i] + corners[t + 1][i] + corners[t + 2][i]) / 3.f;
				}
				float in[3];
				cross3(e2, e1, in);
				const float area = 0.5f * std::sqrt(dot3(in, in));
				if (!(area > 0.f)) {
					continue;
				}
				normalize3(in);
				sampled += area;
				// Inward is behind a surface facing out; in front of one wound the other way.
				float across = rayMeets(corners, middle, in, 1e-3f * second);
				if (!std::isfinite(across)) {
					for (float& i : in) {
						i = -i;
					}
					across = rayMeets(corners, middle, in, 1e-3f * second);
					if (!std::isfinite(across)) {
						continue;
					}
				}
				met += area;
				float centre[3];
				for (int i = 0; i < 3; ++i) {
					centre[i] = middle[i] + in[i] * 0.5f * across;
				}
				const float pick[3] = { std::abs(in[0]) < 0.9f ? 1.f : 0.f, std::abs(in[0]) < 0.9f ? 0.f : 1.f, 0.f };
				float u[3];
				cross3(in, pick, u);
				normalize3(u);
				float v[3];
				cross3(in, u, v);
				float breadth = std::numeric_limits<float>::infinity();
				for (int d = 0; d < kWidthWays; ++d) {
					const float angle = Math::kPi * static_cast<float>(d) / static_cast<float>(kWidthWays);
					float way[3];
					float back[3];
					for (int i = 0; i < 3; ++i) {
						way[i] = std::cos(angle) * u[i] + std::sin(angle) * v[i];
						back[i] = -way[i];
					}
					breadth = (std::min)(breadth, rayMeets(corners, centre, way, 0.f) + rayMeets(corners, centre, back, 0.f));
				}
				widths.emplace_back((std::min)((std::max)(breadth, across), second), area);
			}
			if (solid) {
				*solid = met >= 0.5f * sampled && !widths.empty();
			}
			if (!(met >= 0.5f * sampled) || widths.empty()) {
				return second;
			}
			std::sort(widths.begin(), widths.end());
			float within = 0.f;
			for (const auto& [width, area] : widths) {
				within += area;
				if (within >= kWidthShare * met) {
					return width;
				}
			}
			return widths.back().first;
		}

		// The loose pieces of a mesh's triangles `source`. A piece is the triangles joined by corners at one place, whatever
		// they carry: a box's faces split at its sharp edges, each its own normals, are one box.
		struct Pieces {
			std::vector<int> of;         // each triangle's piece
			std::vector<float> width;    // each piece's strokeWidth
			std::vector<size_t> indices; // each piece's indices
		};
		Pieces findPieces(const Mesh<Vertex3D>& mesh, const std::vector<unsigned int>& source) {
			const auto meshVertices = mesh.vertices.read();
			std::vector<unsigned int> at(source.size());
			meshopt_generateShadowIndexBuffer(at.data(), source.data(), source.size(), &meshVertices[0].position[0],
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
			Pieces pieces;
			pieces.of.resize(source.size() / 3);
			std::vector<int> pieceOf(mesh.vertices.size(), -1);
			std::vector<std::vector<std::array<float, 3>>> corners;
			for (size_t t = 0; t + 2 < source.size(); t += 3) {
				const unsigned int r = find(at[t]);
				if (pieceOf[r] < 0) {
					pieceOf[r] = static_cast<int>(corners.size());
					corners.emplace_back();
					pieces.indices.push_back(0);
				}
				const auto piece = static_cast<size_t>(pieceOf[r]);
				pieces.of[t / 3] = pieceOf[r];
				pieces.indices[piece] += 3;
				for (size_t k = 0; k < 3; ++k) {
					const auto& p = meshVertices[source[t + k]].position;
					corners[piece].push_back({ p[0], p[1], p[2] });
				}
			}
			pieces.width.resize(corners.size());
			// Fewer pieces than kMinPieces drop none, and their widths are never read.
			if (corners.size() >= kMinPieces) {
				for (size_t i = 0; i < corners.size(); ++i) {
					pieces.width[i] = strokeWidth(corners[i]);
				}
			}
			return pieces;
		}

		// The triangles of `source` whose pieces are at least `narrowest` wide -- the kKeptPieces widest whatever their
		// width -- and the widest of those left out.
		std::vector<unsigned int> keepWide(const std::vector<unsigned int>& source, const Pieces& pieces, float narrowest, float& widestDropped) {
			if (pieces.width.size() > kKeptPieces) {
				std::vector<float> widths = pieces.width;
				std::nth_element(widths.begin(), widths.begin() + (kKeptPieces - 1), widths.end(), std::greater<float>());
				narrowest = (std::min)(narrowest, widths[kKeptPieces - 1]);
			}
			widestDropped = 0.f;
			std::vector<unsigned int> kept;
			kept.reserve(source.size());
			for (size_t t = 0; t + 2 < source.size(); t += 3) {
				const float width = pieces.width[static_cast<size_t>(pieces.of[t / 3])];
				if (width >= narrowest) {
					kept.insert(kept.end(), { source[t], source[t + 1], source[t + 2] });
				}
				else {
					widestDropped = (std::max)(widestDropped, width);
				}
			}
			return kept;
		}

		// Mesh::detail, of its `pieces`: the breadth of the narrowest of them, a piece's second side along its own axes (sidesOf)
		// -- a lamp's or a wall's as good as its size, a pole's its thickness: a pole that loses its roundness is another shape
		// however long it is. A change to one of many alike is lost among the rest, the more of them the more: it is weighed
		// against more than the whole they make, by this power of how many times kLoosePiecesLeast they are.
		constexpr float kAmongMany = 0.25f;
		float detailOf(const Mesh<Vertex3D>& mesh, const Pieces& pieces, const float extent) {
			const auto meshVertices = mesh.vertices.read();
			const size_t count = pieces.indices.size();
			if (count >= kMinPieces) {
				return std::pow(static_cast<float>(count) / static_cast<float>(kMinPieces), kAmongMany);
			}
			std::vector<std::vector<std::array<float, 3>>> corners(count);
			for (size_t i = 0; i < mesh.indices.size() / 3 * 3; ++i) {
				const auto& p = meshVertices[mesh.indices[i]].position;
				corners[static_cast<size_t>(pieces.of[i / 3])].push_back({ p[0], p[1], p[2] });
			}
			float least = extent;
			for (const auto& piece : corners) {
				// A triangle of no size is no thing.
				if (const float breadth = secondSide(piece); breadth > 0.f) {
					least = (std::min)(least, breadth);
				}
			}
			return least / extent;
		}

		// Mesh::detail, and each level's widest stroke of the full mesh it has none of left, a share of `extent`
		// (Mesh::lodLost): dropped
		// whole, or collapsed by the simplifier to nothing. A level is made from the one above, so a piece once gone stays
		// gone and the widths only grow down the chain.
		void markLost(Mesh<Vertex3D>& mesh, const float extent) {
			const auto meshVertices = mesh.vertices.read();
			mesh.lodLost.clear();
			if (mesh.lodIndices.empty()) {
				return;
			}
			const Pieces pieces = findPieces(mesh, mesh.indices);
			mesh.detail = detailOf(mesh, pieces, extent);
			const size_t count = pieces.indices.size();
			std::vector<int> pieceOf(mesh.vertices.size(), -1);
			for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
				for (size_t k = 0; k < 3; ++k) {
					pieceOf[mesh.indices[t + k]] = pieces.of[t / 3];
				}
			}
			// A piece's width as a stroke, 0 for one that is no stroke (kStrokeLength), worked out only for those that go.
			std::vector<float> width(count, -1.f);
			const auto widthOf = [&](const size_t piece) {
				if (width[piece] < 0.f) {
					std::vector<std::array<float, 3>> corners;
					for (size_t t = 0; t + 2 < mesh.indices.size(); t += 3) {
						if (static_cast<size_t>(pieces.of[t / 3]) == piece) {
							for (size_t k = 0; k < 3; ++k) {
								const auto& p = meshVertices[mesh.indices[t + k]].position;
								corners.push_back({ p[0], p[1], p[2] });
							}
						}
					}
					width[piece] = pieceWidth(corners).lost;
				}
				return width[piece];
			};
			float lost = 0.f;
			std::vector<char> gone(count, 0);
			for (const auto& level : mesh.lodIndices) {
				std::vector<char> kept(count, 0);
				for (const unsigned int v : level) {
					if (pieceOf[v] >= 0) {
						kept[static_cast<size_t>(pieceOf[v])] = 1;
					}
				}
				for (size_t piece = 0; piece < count; ++piece) {
					if (!kept[piece] && !gone[piece]) {
						gone[piece] = 1;
						lost = (std::max)(lost, widthOf(piece) / extent);
					}
				}
				mesh.lodLost.push_back(lost);
			}
			if (lost == 0.f) {
				mesh.lodLost.clear();
			}
		}

		// The levels past `source` (the last the simplifier reached, `total` its error) of a mesh of loose pieces it can
		// collapse no further: each drops the narrowest of the pieces left, as many as take it to kRatio of the triangles of
		// the one above, and its error is the widest it has dropped as a share of the mesh's extent.
		void dropPieces(Mesh<Vertex3D>& mesh, const std::vector<unsigned int>& source, float total, size_t levels, float extent) {
			const Pieces pieces = findPieces(mesh, source);
			if (pieces.width.size() < kMinPieces) {
				return;
			}
			std::vector<size_t> order(pieces.width.size());
			for (size_t i = 0; i < order.size(); ++i) {
				order[i] = i;
			}
			std::stable_sort(order.begin(), order.end(), [&](const size_t a, const size_t b) { return pieces.width[a] < pieces.width[b]; });
			std::vector<char> dropped(pieces.width.size(), 0);
			size_t next = 0;
			size_t left = source.size();
			for (size_t level = 0; level < levels; ++level) {
				const size_t target = static_cast<size_t>(static_cast<float>(left) * kRatio);
				float widest = 0.f;
				while (left > target && order.size() - next > kKeptPieces) {
					dropped[order[next]] = 1;
					left -= pieces.indices[order[next]];
					widest = (std::max)(widest, pieces.width[order[next]]);
					++next;
				}
				if (left < kMinIndices || widest == 0.f) {
					break;
				}
				std::vector<unsigned int> kept;
				kept.reserve(left);
				for (size_t t = 0; t + 2 < source.size(); t += 3) {
					if (!dropped[static_cast<size_t>(pieces.of[t / 3])]) {
						kept.insert(kept.end(), { source[t], source[t + 1], source[t + 2] });
					}
				}
				total = (std::max)(total, widest / extent);
				mesh.lodIndices.push_back(std::move(kept));
				mesh.lodErrors.push_back(total);
				if (order.size() - next <= kKeptPieces) {
					break;
				}
			}
		}
	}

	float noticedError(const float strays, const float detail) {
		return detail > 0.f ? strays * (std::min)(1.f, strays / (kNoticedShare * detail)) : strays;
	}

	PieceWidth pieceWidth(const std::vector<std::array<float, 3>>& corners) {
		PieceWidth out;
		bool solid = false;
		out.width = strokeWidth(corners, &solid);
		out.lost = solid && sidesOf(corners)[2] >= kStrokeLength * out.width ? out.width : 0.f;
		return out;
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
			const auto meshVertices = mesh.vertices.read();
			int most = -1;
			for (const auto& v : meshVertices) {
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
					const auto& a = meshVertices[mesh.indices[t + k]];
					const auto& b = meshVertices[mesh.indices[t + (k + 1) % 3]];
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
			for (const auto& v : meshVertices) {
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
				const auto& v = meshVertices[k];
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
				const auto& v = meshVertices[k];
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

	SimplifyAttributes simplifyAttributes(const Mesh<Vertex3D>& mesh) {
		const auto meshVertices = mesh.vertices.read();
		SimplifyAttributes out;
		if (mesh.vertices.empty()) {
			return out;
		}
		out.skin = skinnedAttributes(mesh);
		const bool skinned = !out.skin.empty();
		out.data = skinned ? out.skin.data() : &meshVertices[0].texCoords[0];
		out.stride = skinned ? kSkinnedCount * sizeof(float) : sizeof(Vertex3D);
		out.weights = skinned ? kSkinnedWeights : kAttributeWeights;
		out.count = skinned ? kSkinnedCount : kAttributeCount;
		return out;
	}

	void buildMeshLods(Mesh<Vertex3D>& mesh, const MeshLodOptions& options) {
		const auto meshVertices = mesh.vertices.read();
		mesh.lodIndices.clear();
		mesh.lodErrors.clear();
		mesh.lodLost.clear();
		if (mesh.indices.size() < kMinIndices * 2 || mesh.vertices.empty()) {
			return;
		}
		const auto attributesOf = simplifyAttributes(mesh);
		const auto& skin = attributesOf.skin;
		const float* attributes = attributesOf.data;
		const size_t attributeStride = attributesOf.stride;
		const float* attributeWeights = attributesOf.weights;
		const size_t attributeCount = attributesOf.count;

		// The simplifier's errors are shares of this: the longest side of the box round the vertices.
		const float extent = (std::max)(meshopt_simplifyScale(&meshVertices[0].position[0], mesh.vertices.size(), sizeof(Vertex3D)), 1e-6f);
		// `from` collapsed toward `target` indices, straying by no more than `limit`; `error` how far it did.
		const auto collapse = [&](const std::vector<unsigned int>& from, const size_t target, const float limit, float& error) {
			error = 0.f;
			if (from.size() <= target) {
				return from;
			}
			std::vector<unsigned int> out(from.size());
			const size_t count = meshopt_simplifyWithAttributes(out.data(), from.data(), from.size(),
				&meshVertices[0].position[0], mesh.vertices.size(), sizeof(Vertex3D),
				attributes, attributeStride, attributeWeights, attributeCount, nullptr,
				target, limit, options.lockBorder ? meshopt_SimplifyLockBorder : 0, &error);
			out.resize(count);
			return out;
		};

		std::vector<unsigned int> source = mesh.indices;
		// Each level is simplified from the one before, so its error from the full mesh is at most the sum of the steps'.
		float total = 0.f;
		for (size_t level = 0; level < kMaxLevels; ++level) {
			const size_t target = static_cast<size_t>(static_cast<float>(source.size()) * kRatio) / 3u * 3u;
			if (target < kMinIndices) {
				break;
			}
			const float limit = options.errorPerLevel * static_cast<float>(1u << level);
			float error = 0.f;
			std::vector<unsigned int> simplified = collapse(source, target, limit, error);
			// A mesh of loose pieces may get there straying less by dropping its narrowest pieces than by collapsing them: a
			// branch the simplifier cannot narrow any further it shortens instead, and strays by its length, where dropping
			// it strays by its width (strokeWidth). So the level is, when that strays less than collapsing alone, the least
			// `narrowest` -- by halves of an octave down from the limit -- for which dropping the pieces narrower than it
			// and collapsing the rest within it gets to the target.
			const Pieces pieces = findPieces(mesh, source);
			if (pieces.width.size() >= kMinPieces) {
				const auto mixed = [&](const float narrowest, float& strayed) {
					float widest = 0.f;
					const auto kept = keepWide(source, pieces, narrowest * extent, widest);
					float collapsed = 0.f;
					auto out = collapse(kept, target, narrowest, collapsed);
					strayed = (std::max)(widest / extent, collapsed);
					return out;
				};
				// Taken when it gets to the target straying less, or when neither gets there and it has fewer.
				const auto take = [&](std::vector<unsigned int>&& out, const float strayed) {
					const bool reached = out.size() <= target;
					const bool was = simplified.size() <= target;
					if ((reached && (!was || strayed < error)) || (!reached && !was && out.size() < simplified.size())) {
						simplified = std::move(out);
						error = strayed;
					}
					return reached;
				};
				// Made first, then taken: an argument's order of making is the compiler's.
				const auto tryAt = [&](const float narrowest) {
					float strayed = 0.f;
					auto out = mixed(narrowest, strayed);
					return take(std::move(out), strayed);
				};
				if (tryAt(limit)) {
					// The last of the halves of an octave below the limit that still gets there, between `reaches` and `fails`.
					int reaches = 0;
					int fails = kNarrowSteps + 1;
					while (fails - reaches > 1) {
						const int mid = (reaches + fails) / 2;
						if (tryAt(limit * std::exp2(-0.5f * static_cast<float>(mid)))) {
							reaches = mid;
						}
						else {
							fails = mid;
						}
					}
				}
			}
			// It stops early on a mesh it cannot collapse further without breaking the surface. Whatever it did reach is
			// the last level: another one would be the same triangles under a different id. A mesh of loose pieces goes on
			// by dropping them.
			if (simplified.empty() || static_cast<float>(simplified.size()) > static_cast<float>(source.size()) * kKeepBelow) {
				dropPieces(mesh, source, total, kMaxLevels - level, extent);
				break;
			}
			source = simplified;
			mesh.lodIndices.push_back(std::move(simplified));
			total += error;
			mesh.lodErrors.push_back(total);
		}
		markLost(mesh, extent);

		// Every level's triangles, the whole mesh's among them, in the order the GPU's vertex cache takes best: a vertex
		// shaded once for the triangles round it, not again for each (meshopt_optimizeVertexCache; the same triangles, the
		// vertices as they are). A skinned mesh keeps its own: an application may lay what grows on it by its triangles
		// in their order (hair on a face), and a different order would lay it anew.
		if (skin.empty()) {
			meshopt_optimizeVertexCache(mesh.indices.data(), mesh.indices.data(), mesh.indices.size(), mesh.vertices.size());
			for (auto& level : mesh.lodIndices) {
				meshopt_optimizeVertexCache(level.data(), level.data(), level.size(), mesh.vertices.size());
			}
		}
	}

	namespace {
		// All that buildMeshLods makes of a mesh, written and read alike.
		template <class File, class MeshOf>
		void carryLods(File& file, MeshOf& mesh) {
			auto levels = static_cast<uint32_t>(mesh.lodIndices.size());
			file.value(levels);
			if constexpr (!std::is_const_v<MeshOf>) {
				if (levels > kMaxLevels) {
					file.fail();
					return;
				}
				mesh.lodIndices.resize(levels);
			}
			file.vector(mesh.indices); // put in the order the vertex cache takes best
			for (auto& level : mesh.lodIndices) {
				file.vector(level);
			}
			file.vector(mesh.lodErrors);
			file.vector(mesh.lodLost);
			file.value(mesh.detail);
		}
	}

	void buildMeshLods(const std::span<Mesh<Vertex3D>* const> meshes, const MeshLodOptions& options, const std::string& file) {
		if (BinaryCache::Reader reader(file); reader) {
			// Not into the meshes till it all is known to be there.
			std::vector<Mesh<Vertex3D>> kept(meshes.size());
			uint64_t count = 0;
			reader.value(count);
			if (count != meshes.size()) {
				reader.fail();
			}
			for (size_t k = 0; reader && k < kept.size(); ++k) {
				carryLods(reader, kept[k]);
				if (kept[k].indices.size() != meshes[k]->indices.size()) {
					reader.fail();
				}
			}
			if (reader) {
				for (size_t k = 0; k < kept.size(); ++k) {
					auto& mesh = *meshes[k];
					mesh.indices = std::move(kept[k].indices);
					mesh.lodIndices = std::move(kept[k].lodIndices);
					mesh.lodErrors = std::move(kept[k].lodErrors);
					mesh.lodLost = std::move(kept[k].lodLost);
					mesh.detail = kept[k].detail;
				}
				return;
			}
		}
		Tasks::forEach(meshes.size(), [&](const size_t k) { buildMeshLods(*meshes[k], options); }, 1, "Levels of detail");
		BinaryCache::Writer writer(file);
		writer.value(static_cast<uint64_t>(meshes.size()));
		for (const auto* mesh : meshes) {
			carryLods(writer, *mesh);
		}
		writer.commit();
	}

	void markOneSided(Mesh<Vertex3D>& mesh) {
		const auto meshVertices = mesh.vertices.read();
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
		for (const auto& v : meshVertices) {
			if (v.boneIDs[0] >= 0) {
				return;
			}
		}
		mesh.oneSided = seenBackShare(mesh, corners) <= kSideBackShare;
	}
}
