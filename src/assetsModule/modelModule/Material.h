#pragma once
#include <string>
#include <string_view>
#include <unordered_map>
#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

namespace AssetsModule { class Texture; }

namespace SFE {
	// What `texture` is on the device now: made again with each device (Render::DeviceLife), so read each time, never kept.
	Render::TextureHandle deviceTexture(const AssetsModule::Texture* texture);

	enum MaterialType : uint8_t {
		CUSTOM = 0,
		DIFFUSE = 1,
		NORMALS,
		SPECULAR,
		ROUGHNESS,
		METALLIC,
		SUBSURFACE,
		// Textures laid over parts of the surface by where they are rather than by their texture coordinates; see
		// MaterialComponent::triplanar.
		TRIPLANAR_ALBEDO,
		TRIPLANAR_NORMALS,
		TRIPLANAR2_ALBEDO,
		TRIPLANAR2_NORMALS,
		// The glTF occlusionTexture: its red channel darkens only the ambient and indirect light, never the sun or the lamps.
		OCCLUSION,
		// The glTF emissiveTexture: what the surface gives off by itself, times Material::emissive.
		// Kept after the engine's own: the material binding layout runs DIFFUSE..USER3 (Render::materialTextureLayout).
		EMISSIVE,
		// Four textures for an application's own shaders: the engine binds them in a material's set (set 1, 13-16, clear
		// when not given) and never reads them; what each holds is the shader's that draws the material.
		USER0,
		USER1,
		USER2,
		USER3,
		// The surface's heights for its relief (Material::relief), in red unless its channels say (MapChannels).
		HEIGHT,
		// How long its fur is over it (Material::fur), in red unless its channels say: the material binding layout runs
		// DIFFUSE..FUR.
		FUR,
		// How much of the light that gets into a transparent surface goes on through it (Material::transmission), in red:
		// read by the transparent surfaces' shaders alone (GpuMaterialTable::transparentTextures).
		TRANSMISSION
	};

	// Which of its texture's channels a slot reads, for a map packed with others in one picture -- a ground's colour and
	// height in one, its normal's x and y, roughness and occlusion in another, the same picture in several slots: r 0,
	// g 1, b 2, a 3. None named, the slot's own way: a normal map's rgb, roughness green, metalness blue, specular,
	// occlusion, height and fur's length red. One for a map of one value; two for a normal map's x and y, its z made
	// again as a unit vector's out of the surface. The shaders read them (SfeMaterial::channels).
	struct MapChannels {
		uint8_t count = 0;
		uint8_t from[2]{};
		bool operator==(const MapChannels&) const = default;

		// From letters of rgba in the map's own order ("g", "rg"; "" the slot's own way); false, and `out` as it was, for
		// anything else.
		static bool read(std::string_view letters, MapChannels& out) {
			constexpr std::string_view kNames = "rgba";
			if (letters.size() > 2) {
				return false;
			}
			MapChannels made;
			for (const char letter : letters) {
				const auto at = kNames.find(letter);
				if (at == std::string_view::npos) {
					return false;
				}
				made.from[made.count++] = static_cast<uint8_t>(at);
			}
			out = made;
			return true;
		}
		// The letters it was read from.
		std::string letters() const {
			std::string out;
			for (uint8_t i = 0; i < count; ++i) {
				out += "rgba"[from[i] & 3];
			}
			return out;
		}
	};

	// A surface's relief from a height map: how far the surface goes in and out of its mesh, drawn by parallax occlusion
	// (each pixel's texture coordinates moved to where the eye's ray meets the heights) and, where `displace`, by the mesh
	// itself cut finer by tessellation and moved along its normal, so its outline is the relief's too. None while `depth`
	// is 0. The heights lie on the texture coordinates of the first set.
	struct Relief {
		// Metres from the map's lowest to its highest.
		float depth = 0.f;
		// The map's value that lies on the mesh: lower goes in, higher stands out. The map is the HEIGHT slot's, in the
		// channel it names (MapChannels): a ground's albedo with its height in alpha is that picture in HEIGHT too, "a".
		float mid = 0.5f;
		// The map read the other way up, 1 - h: a depth map, whose white is the lowest. Its normal map is the surface's as it is.
		bool invert = false;
		// Parallax occlusion in the fragment shader.
		bool parallax = true;
		// Its search's most steps along the ray, taken seen edge-on; seen square on it takes a quarter of them.
		float steps = 24.f;
		// 0..1: how dark what the relief hides from the sun is drawn (its own shadow, traced towards the sun).
		float shade = 0.f;
		// The depth where the ray met the heights written for the pixel: what stands in the surface goes into it as into
		// the relief, not into the flat mesh. Costs the early depth test.
		bool depthOffset = false;
		// The mesh tessellated and moved by the heights.
		bool displace = false;
		// The tessellation's triangle edges, pixels on screen.
		float edgePixels = 8.f;
		// Metres from the eye past which the displacement gives way to parallax, over its last quarter.
		float far = 30.f;
	};

	// A surface's fur: shells over it, each a layer of strands cut out at its height above the surface, drawn by the
	// G-buffer after the surface itself (g_buffer_fur.vs, .fs), out to `far` metres from the eye and fewer of them over
	// its last half. None while `length` is 0. The FUR map's red says how long it is over the surface, on the first set's
	// coordinates (white all of `length`, black none: eyes, a nose, hooves); white without one.
	struct Fur {
		// Metres its strands stand at the longest.
		float length = 0.f;
		// Layers it is drawn in, up to 64: the more, the smoother its strands are seen from the side.
		float shells = 16.f;
		// Strands across a unit of the first set's coordinates: about one a texel of a map of that size.
		float density = 600.f;
		// A strand's width at its root, a share of the room each has (1: they touch); it tapers to nothing at its tip.
		float thickness = 0.8f;
		// How far its tips hang down with their weight, a share of its length.
		float droop = 0.3f;
		// How dark it is at its roots, 0 as at its tips to 1 black: the light that gets in among the strands.
		float rootShade = 0.5f;
		// Metres from the eye it is drawn to.
		float far = 20.f;
	};

	struct MaterialTexture {
		// The picture, not what the device holds of it (deviceTexture): that is made again with each device.
		const AssetsModule::Texture* texture = nullptr;
		int uniformSlot = 0;
		MaterialType type = MaterialType::CUSTOM;
		int uvSet = 0;
		// The file it was read from; empty for one made in memory.
		std::string path;
		// Which of its channels the slot reads.
		MapChannels channels;
	};

	struct Material {
		MaterialTexture& operator[](MaterialType type) { return materialTextures[type]; }
		MaterialTexture* tryGetTexture(MaterialType type) {
			const auto it = materialTextures.find(type);

			if (it != materialTextures.cend()) {
				return &it->second;
			}

			return nullptr;
		}

		std::unordered_map<MaterialType, MaterialTexture> materialTextures;
		// The material's name in the file it was loaded from: what a game finds a part of a model by (a lamp's glass).
		std::string name;
		// A fragment shader of its own (a content path), empty for the engine's own.
		std::string fragmentShader;
		bool castsShadow = true;
		bool transparent = false;
		bool alphaCutout = false;
		bool alphaFromMaps = false;
		float opacity = 1.f;
		float ior = 1.5f;
		// Transparent: how much of the light that gets into it goes on through it (glTF's KHR_materials_transmission), 1
		// glass to 0 a surface that hides what is behind it by its opacity. See MaterialComponent::transmission.
		float transmission = 1.f;
		float roughness = 0.5f;
		float metallic = 0.f;
		float alphaCutoff = 0.f;
		float specFactor = 1.f;
		float clearcoat = 0.f;
		float clearcoatRough = 0.04f;
		// glTF baseColorFactor: multiplies the albedo texture, or is the albedo where there is none.
		Math::Vec3 baseColor{ 1.f, 1.f, 1.f };
		// glTF emissiveFactor times its emissive strength: the light the surface gives off, in the lighting's units, times
		// the emissive texture where there is one. None by default.
		Math::Vec3 emissive{ 0.f, 0.f, 0.f };
		// Metres thick the body is that a cut-out or transparent surface bounds (glTF KHR_materials_volume's thickness): a tuft
		// of needles drawn as its outside, a lens; 0 a thin leaf, a pane. See MaterialComponent::thickness.
		float thickness = 0.f;
		// How much of the light behind it comes through it, 0 none to 1 (glTF's KHR_materials_diffuse_transmission factor). See
		// MaterialComponent::translucency.
		float translucency = 0.f;
		// A cut-out of crossed cards that fades as a card turns edge-on to the eye (its node's glTF extras "edgeFade").
		// See MaterialComponent::edgeFade.
		bool edgeFade = false;
		// Its own light (`emissive`) a fill of its shade, as a painter's, rather than a glow: dimmed with the sky's light (its
		// node's glTF extras "fillLight"). See MaterialComponent::fillLight.
		bool fillLight = false;
		// Its relief from a height map (its node's glTF extras "relief...": ModelLoader).
		Relief relief;
		// Its fur (its node's glTF extras "fur...": ModelLoader).
		Fur fur;
		// How much of it is skin, 0 none to 1 (its node's glTF extras "skin"). See MaterialComponent::skin.
		float skin = 0.f;
		// The first set's texture coordinates times this: a tiling texture repeated so many times over the mesh.
		Math::Vec2 uvScale{ 1.f, 1.f };
	};
}
