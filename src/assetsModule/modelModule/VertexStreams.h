#pragma once
#include <cstddef>
#include <cstdint>
#include <shared_mutex>
#include <unordered_map>
#include <vector>

#include "Vertex.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	// A mesh's vertices as the GPU keeps them (MeshVaoRegistry): in two streams, each a vertex buffer of its own at the
	// binding of its place here, so a pass reads only what it draws by. A shadow or a depth is drawn by where a surface is
	// and what of it is cut out, the first stream alone, a quarter of a Vertex3D; the shading adds how it is turned, 8 bytes.
	// How a vertex hangs from bones is in neither: few do, so a vertex that does names its place in a list of its own
	// (SkinList). Read whole, a vertex 112 bytes long cost the sun's cascades three 32-byte
	// reads of memory for the twenty or so bytes they used.
	namespace VertexStreams {
		// Where it is and what of it is cut out: 32 bytes, one read.
		struct Place {
			float position[3];
			float texCoords[2];
			float texCoords1[2];
			// What it hangs on, 0 on nothing. Its highest bit kOnBones: bones, the rest its place among the skins (SkinList).
			// Else the limb of a plant, its place in the limbs' buffer (Limbs::attach, sfe_wind.glsl's sfeWindLimbs); Limbs::attach
			// marks it in the colour, which no shader reads otherwise.
			uint32_t hangs;
		};
		static_assert(sizeof(Place) == 32);
		constexpr uint32_t kOnBones = 0x80000000u; // sfe_vertex_input.glsl's kSfeOnBones

		// How it is turned, 8 bytes: its normal and its tangent, each folded onto an octahedron (its two parts in 16 bits,
		// the tangent's second in 15: a hundredth of a degree), and in the tangent's highest bit which side of the two its
		// bitangent is on, 1 against the normal's cross with the tangent -- all the shaders ask of a bitangent.
		// sfe_vertex_surface.glsl opens them.
		struct Surface {
			uint32_t normal;
			uint32_t tangent;
		};
		static_assert(sizeof(Surface) == 8);
		// A direction of no length: none (a mesh without tangents), which opens as nought. No direction folds to it.
		constexpr uint32_t kNoDirection = 0x8000u;

		// The bones it hangs from, -1 for none, and their weights in 65535ths, 16 bytes.
		struct Skin {
			int16_t bones[4];
			uint16_t weights[4];
			bool operator==(const Skin&) const = default;
		};
		static_assert(sizeof(Skin) == 16);
		Skin skinOf(const Vertex3D& vertex);
		// Whether it hangs from any: the loader fills a vertex's bones from the first slot on.
		inline bool onBones(const Vertex3D& vertex) { return vertex.boneIDs[0] >= 0; }

		// The ways the vertices of all the meshes hang from bones, each once: a stiff part's thousands of vertices on one bone
		// have one, a mesh on none has none. Held beside every vertex instead they were a third of the vertices' room, most
		// of it for meshes that hang from nothing. Only ever added to, so a place told stays. Added to by one thread at a time;
		// looked up by any.
		class SkinList {
		public:
			// Those of `count` vertices not in it yet put at its end.
			void add(const Vertex3D* vertices, size_t count);
			// A vertex's place, once it was added; nothing (0, Place::hangs of what hangs on nothing) for one that was not.
			uint32_t hangsOf(const Vertex3D& vertex) const;
			// All there are, in the order of their places: for the thread that adds.
			const std::vector<Skin>& all() const { return mAll; }

		private:
			struct Hash {
				size_t operator()(const Skin& skin) const;
			};
			mutable std::shared_mutex mMutex;
			std::vector<Skin> mAll;
			std::unordered_map<Skin, uint32_t, Hash> mPlaces;
		};

		enum Binding : uint32_t { kPlace = 0, kSurface = 1, kCount = 2 };

		// `count` vertices from `from` into the streams, those on bones by their places among `skins`.
		void pack(const Vertex3D* from, size_t count, const SkinList& skins, Place* place, Surface* surface);
		// The limb a vertex hangs on by the mark Limbs::attach puts in its colour (its place in red, 2 in alpha), 0 for none.
		uint32_t limbOf(const Vertex3D& vertex);
		// A pipeline's vertex input for a mesh of the registry: the bindings, and the attributes at the locations every mesh
		// shader takes them (0 position, 1 the surface's two words, 2 texCoords, 7 texCoords1, 8 what it hangs on).
		Render::VertexLayoutDesc layout();
	}
}
