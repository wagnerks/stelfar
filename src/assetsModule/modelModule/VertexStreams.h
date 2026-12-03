#pragma once
#include <cstddef>
#include <cstdint>

#include "Vertex.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE {
	// A mesh's vertices as the GPU keeps them (MeshVaoRegistry): in three streams, each a vertex buffer of its own at the
	// binding of its place here, so a pass reads only what it draws by. A shadow or a depth is drawn by where a surface is
	// and what of it is cut out, the first stream alone, a quarter of a Vertex3D; the shading adds how it is turned; only
	// what hangs from bones reads the third. Read whole, a vertex 112 bytes long cost the sun's cascades three 32-byte
	// reads of memory for the twenty or so bytes they used.
	namespace VertexStreams {
		// Where it is and what of it is cut out: 32 bytes, one read.
		struct Place {
			float position[3];
			float texCoords[2];
			float texCoords1[2];
			// The limb of a plant it hangs on, its place in the limbs' buffer (Limbs::attach, sfe_wind.glsl's sfeWindLimbs),
			// 0 on none. Limbs::attach marks it in the colour, which no shader reads otherwise.
			uint32_t limb;
		};
		static_assert(sizeof(Place) == 32);

		// How it is turned: its normal, tangent and bitangent at unit length in signed 16-bit parts (a 32767th: a
		// hundredth of a degree), 24 bytes.
		struct Surface {
			int16_t normal[4];
			int16_t tangent[4];
			int16_t biTangent[4];
		};
		static_assert(sizeof(Surface) == 24);

		// The bones it hangs from, -1 for none, and their weights in 65535ths, 16 bytes.
		struct Skin {
			int16_t bones[4];
			uint16_t weights[4];
		};
		static_assert(sizeof(Skin) == 16);

		enum Binding : uint32_t { kPlace = 0, kSurface = 1, kSkin = 2, kCount = 3 };

		// `count` vertices from `from` into the three streams.
		void pack(const Vertex3D* from, size_t count, Place* place, Surface* surface, Skin* skin);
		// The limb a vertex hangs on by the mark Limbs::attach puts in its colour (its place in red, 2 in alpha), 0 for none.
		uint32_t limbOf(const Vertex3D& vertex);
		// A pipeline's vertex input for a mesh of the registry: the three bindings, and the attributes at the locations
		// every mesh shader takes them (0 position, 1 normal, 2 texCoords, 3 tangent, 4 biTangent, 5 bone ids, 6 weights,
		// 7 texCoords1, 8 the limb as a uint).
		Render::VertexLayoutDesc layout();
	}
}
