#pragma once

#include <algorithm>
#include <array>
#include <string>

#include "assetsModule/modelModule/Material.h"
#include "componentsModule/SurfaceMotion.h"
#include "ecss/Types.h"
#include "mathModule/Forward.h"
#include "rhi/RenderHardwareInterface.h"

namespace SFE::ComponentsModule {
	constexpr int MaxMaterialTexturesCount = 19;
	static_assert(MaxMaterialTexturesCount >= SFE::TRANSMISSION, "a slot each, DIFFUSE..TRANSMISSION");
	inline constexpr const char* DefaultGBufferVS = "shaders/g_buffer.vs";
	inline constexpr const char* DefaultGBufferFS = "shaders/g_buffer.fs";
	inline constexpr const char* DefaultGBufferMaskedFS = "shaders/g_buffer_masked.fs";
	// DefaultGBufferFS without its cut-out path, for a material with nothing to discard; GpuScene picks it.
	inline constexpr const char* DefaultGBufferSolidFS = "shaders/g_buffer_solid.fs";
	// The two of them writing the depth where the eye's ray met the relief (SFE::Relief::depthOffset); GpuScene picks them.
	inline constexpr const char* DefaultGBufferReliefFS = "shaders/g_buffer_relief.fs";
	inline constexpr const char* DefaultGBufferReliefSolidFS = "shaders/g_buffer_relief_solid.fs";
	// The tessellation of a displaced relief (SFE::Relief::displace) over DefaultGBufferVS: GeometryPass draws its groups so.
	inline constexpr const char* DefaultGBufferReliefTCS = "shaders/g_buffer_relief.tesc";
	inline constexpr const char* DefaultGBufferReliefTES = "shaders/g_buffer_relief.tese";
	// A furred surface's shells (SFE::Fur) over DefaultGBufferVS's: GeometryPass draws them after its group.
	inline constexpr const char* DefaultGBufferFurVS = "shaders/g_buffer_fur.vs";
	inline constexpr const char* DefaultGBufferFurFS = "shaders/g_buffer_fur.fs";
	// A transparent material's, unless it names one of its own (TransparentPass).
	inline constexpr const char* DefaultGlassFS = "shaders/glass.fs";
	// How a material is drawn into the G-buffer (MaterialRules::drawClass): Solid, Cutout where its shader discards by its
	// alpha (the cut-out turn, after the solid surfaces), Ground the ground (last, and under the dense patch).
	enum class DrawClass : uint8_t { Solid, Cutout, Ground };

	struct MaterialData {
		int slot = 0;
		// The picture, not what the device holds of it, which is made again with each device: read that by device().
		const AssetsModule::Texture* texture = nullptr;
		int uvSet = 0;
		// Which of the texture's channels the slot reads: the same picture may fill several slots, each from its own.
		SFE::MapChannels channels;

		Render::TextureHandle device() const { return deviceTexture(texture); }
	};

	struct Materials {
		void addMaterial(MaterialData data) {
			if (materialsCount < MaxMaterialTexturesCount) {
				material[materialsCount++] = std::move(data);
			}
		}
		void clearMaterials() {
			materialsCount = 0;
		}

		MaterialData material[MaxMaterialTexturesCount];
		uint8_t materialsCount = 0;
	};

	struct MaterialComponent {
		Materials materials;
		// The model's material it was made from (SFE::Material::name), empty for one made otherwise.
		std::string name;
		std::string vertexShader = DefaultGBufferVS;
		std::string fragmentShader = DefaultGBufferFS;
		// Drawn over the lit scene, blended (TransparentPass): as glass, or by a fragment shader of its own when it names one
		// (with sfe_transparent.glsl's inputs).
		bool transparent = false;
		// Transparent, and seen as one surface: its nearest only, none of it through the rest of it -- a hand's fingers
		// not through its palm (TransparentPass lays its depth first).
		bool solidGlass = false;
		bool alphaFromMaps = false;
		// A cut-out let through by its alpha's share, stippled (hair, fur in cards), not cut at the cutoff. The application's to
		// say: no model file has a word for it.
		bool alphaDither = false;
		float opacity = 1.f;
		float ior = 1.5f;
		// Of a transparent surface: how much of the light that gets into it goes on through it, times its TRANSMISSION map's
		// red. 1 is glass, its opacity how strongly its colour filters what is seen through it. 0 is a surface lit as any
		// other and laid over what is behind it by its opacity (a coloured film, a cloth trim on a clear robe).
		float transmission = 1.f;
		float roughness = 0.5f;
		float metallic = 0.f;
		float alphaCutoff = 0.f;
		float specFactor = 1.f;
		float clearcoat = 0.f;
		float clearcoatRough = 0.04f;
		// Multiplies the albedo; glass takes it as the colour it filters light through.
		Math::Vec3 tint{ 1.f, 1.f, 1.f };
		// The light it gives off by itself (a lamp's glass, a lit screen), times its EMISSIVE texture: added to the lit
		// colour, never shadowed. None by default.
		Math::Vec3 emissive{ 0.f, 0.f, 0.f };
		// How much of the light falling on its other side a surface lets through, scattered, 0 none to 1: a leaf, a sheet of
		// paper, cloth. Over 0 it is thin (thin()): lit from behind it glows, in the colour the application gives that light
		// (SfeLitSurface::through), and the ambient occlusion and the shadows take it for a sheet among others, not a wall. Said by
		// whoever knows what it is, its glTF material (KHR_materials_diffuse_transmission's factor) or the application: a cut-out does not
		// say it, as a chain-link fence and a grille are cut out too.
		float translucency = 0.f;
		// Metres thick the body is that this surface bounds, 0 for a thin sheet. A cut-out's (a tuft of needles drawn as its outside): its back
		// faces are the inside of that body, lit with their normals turned round, so the underside of a bough is in its own
		// shade. Light comes through it by `translucency`, less where its thickness (its SUBSURFACE map) is more. A thin
		// sheet's two sides share one normal. Of glass: a body of it, which bends what is seen through it, the further the
		// thicker it is (a lens, a ball, a crumpled film), rather than a wall of it, which only filters and mirrors (a pane, a bottle).
		float thickness = 0.f;
		// A cut-out of cards crossed about a clump (a drawn crown's): each card fades, dithered, as it turns edge-on to the
		// eye, where its picture would be squashed into a dark streak across the clump; one of three crossed square to
		// each other always faces the eye enough to stay (sfe_gbuffer_masked.glsl). Its shadow stays whole.
		bool edgeFade = false;
		// Its own light is a fill that keeps its shade from black, as a painter lights a shade, rather than a glow: it dims
		// as the sky's light does under a roof and under what stands over it, a wood's crowns (deferred_shading.fs), where a
		// lamp's glass keeps all of its light. Given as a glow, a drawn crown's fill glowed pale under a wood's canopy, the
		// sky's light gone there and the fill alone lighting its shade.
		bool fillLight = false;
		Sway sway = Sway::None;
		// Not drawn at all: a part of a model switched off, such as a hairstyle nobody wears.
		bool hidden = false;
		// Not drawn, but its shadow is: a head the first person camera is inside.
		bool shadowOnly = false;
		// Drawn, but casting no shadow: a flame.
		bool castsShadow = true;
		// A ground seen from above (DrawClass::Ground): drawn after everything else, its back faces culled, and a level
		// coarser past GraphicsSettings::terrainLodDistance. Set by whoever makes the ground's material. Which mesh the dense
		// patch near the camera is drawn over is the patch's (TerrainPatch::host), not the material's.
		bool ground = false;
		// The application's own numbers for its shaders, eight a material (SfeMaterial::user): the engine passes them on and
		// never reads them; what each lane means is the shader's that draws the material.
		std::array<Math::Vec4, 2> user{};
		// How much of its cut-out surface is gone, 0 none to 1 all: each triangle (a leaf) goes at its own point on the way
		// (sfePieceKey), and what of a gone piece stays, and in what colour, is the application's (sfe_user_dissolve.glsl).
		float dissolve = 0.f;
		// Which set of decals lies on it (Render::Decals), 0 for none: read in the surface's rest position.
		uint32_t decalSet = 0;
		// Where the texture coordinates fall inside `uv` (u min, v min, u max, v max), the surface takes the
		// TRIPLANAR_ALBEDO and TRIPLANAR_NORMALS textures instead (the second: TRIPLANAR2_*), projected along the
		// model's axes, a repeat every `metres`: bark on a trunk, or stone and moss on a rock, whose coordinates only
		// pick colours out of a palette. `metres` 0 for none.
		struct Triplanar {
			float uv[4]{};
			float metres = 0.f;
			// The texture's u and v swapped: bark whose grain should run along a log lying down instead of up a trunk.
			bool rotated = false;
		};
		static constexpr size_t kTriplanarLayers = 2;
		Triplanar triplanar[kTriplanarLayers];
		// Its relief from a height map, parallax and displacement (SFE::Relief): none while its depth is 0.
		SFE::Relief relief;
		// The first set's texture coordinates times this: a tiling texture repeated so many times over the mesh.
		Math::Vec2 uvScale{ 1.f, 1.f };
		// Its fur (SFE::Fur): none while its length is 0.
		SFE::Fur fur;
		// How much of it is skin, 0 none to 1: the light scatters under its texels as under skin, as much as this or as the
		// application makes of it texel by texel (sfeUserSkin: the eyes, the teeth and the brows drawn on the same texture
		// are not skin). Said by whoever knows it is skin: its node's glTF extras "skin", or the application. A brown
		// surface is not skin by its colour: earth, bark, wood and a deer's hide stay as they are.
		float skin = 0.f;
		// Whether it is a thin sheet that light comes through, rather than a body.
		bool thin() const {
			return translucency > 0.f && !thick();
		}
		// Whether it bounds a body rather than being a thin sheet.
		bool thick() const {
			return thickness > 0.f;
		}
		// Whether its fur is drawn: under the default vertex shader, whose shells the fur's are; not the ground.
		bool furred() const {
			return fur.length > 0.f && fur.shells >= 1.f && !ground && (vertexShader.empty() || vertexShader == DefaultGBufferVS);
		}
		// Whether it is drawn tessellated, its mesh moved by its relief: the default vertex shader's, not the ground.
		bool tessellated() const {
			return relief.depth > 0.f && relief.displace && !ground && vertexShader == DefaultGBufferVS;
		}
	};

	inline MaterialComponent fromAssetMaterial(const SFE::Material& src) {
		MaterialComponent out;
		out.name = src.name;
		out.transparent = src.transparent;
		out.alphaFromMaps = src.alphaFromMaps;
		out.opacity = src.opacity;
		out.ior = src.ior;
		out.transmission = src.transmission;
		out.roughness = src.roughness;
		out.metallic = src.metallic;
		out.alphaCutoff = src.alphaCutoff;
		out.specFactor = src.specFactor;
		out.clearcoat = src.clearcoat;
		out.clearcoatRough = src.clearcoatRough;
		out.tint = src.baseColor;
		out.emissive = src.emissive;
		out.translucency = src.translucency;
		out.thickness = src.thickness;
		out.edgeFade = src.edgeFade;
		out.fillLight = src.fillLight;
		out.relief = src.relief;
		out.fur = src.fur;
		out.skin = src.skin;
		out.uvScale = src.uvScale;
		if (src.alphaCutout) {
			out.fragmentShader = DefaultGBufferMaskedFS;
		}
		if (!src.fragmentShader.empty()) {
			out.fragmentShader = src.fragmentShader;
		}
		out.castsShadow = src.castsShadow;
		for (const auto& [type, tex] : src.materialTextures) {
			if (!tex.texture) {
				continue;
			}
			out.materials.addMaterial({ tex.uniformSlot, tex.texture, tex.uvSet, tex.channels });
		}
		return out;
	}
}

template<> struct ecss::AllowNonTrivial<SFE::ComponentsModule::MaterialComponent> : std::true_type {};

using SFE::ComponentsModule::MaterialComponent;
