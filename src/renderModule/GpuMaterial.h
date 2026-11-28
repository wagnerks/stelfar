#pragma once

#include <cstddef>

namespace SFE::Render {
	// Mirrors SfeMaterial in shaders/sfe_material_table.glsl.
	struct GpuMaterial {
		float roughness = 0.5f;
		float metallic = 0.f;
		float mapMask = 0.f;
		float alphaCutoff = 0.f;
		float uvSel = 0.f;
		float specFactor = 1.f;
		float clearcoat = 0.f;
		float clearcoatRough = 0.04f;
		float tint[3]{ 1.f, 1.f, 1.f };
		float opacity = 0.22f;
		float ior = 1.52f;
		float casterOpacity = 1.f;
		float shadowCutoff = 0.f;
		float albedoSlot = 0.f; // glass: index into glassTextures()
		float triplanarUv[4]{};
		float triplanarUv2[4]{};
		float triplanarRepeat[2]{}; // repeats a metre, per layer; 0 for none
		float triplanarRotated = 0.f; // bit 1 the first layer's u and v swapped, bit 2 the second's
		float dissolve = 0.f; // 108: MaterialComponent::dissolve
		float emissive[3]{}; // 112: the light it gives off, times its EMISSIVE texture
		float decalSet = 0.f; // 124: MaterialComponent::decalSet; std430 starts user[] on the next 16 bytes
		float user[8]{}; // 128: MaterialComponent::user, two vec4
		// 160: MaterialComponent::relief -- depth (metres, 0 for none), mid, steps, shade.
		float relief[4]{};
		// 176: one unused (where the relief's channel was: its map's is in `channels`), flags (1 parallax, 2 depth offset,
		// 4 displaced, 8 inverted), edge pixels, far.
		float relief2[4]{};
		// 192: MaterialComponent::uvScale, then MaterialComponent::skin (0..1), and which channel of its texture each map is
		// read from (MaterialRules::gBufferChannels).
		float uvScale[2]{ 1.f, 1.f };
		float skin = 0.f;
		float channels = 0.f;
		// 208: MaterialComponent::fur -- length (metres, 0 for none), shells, density, thickness.
		float fur[4]{};
		// 224: the fur's droop, root shade, far, and one unused.
		float fur2[4]{};
	};
	static_assert(sizeof(GpuMaterial) == 240, "must match the std430 SfeMaterial (sfe_material_table.glsl)");
	static_assert(offsetof(GpuMaterial, user) == 128, "user[] is vec4-aligned in std430");
	static_assert(offsetof(GpuMaterial, relief) == 160 && offsetof(GpuMaterial, uvScale) == 192, "relief and relief2 are vec4s");
	static_assert(offsetof(GpuMaterial, skin) == 200, "skin after uvScale, a float on 4");
	static_assert(offsetof(GpuMaterial, fur) == 208 && offsetof(GpuMaterial, fur2) == 224, "fur and fur2 are vec4s");
}
